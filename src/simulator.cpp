#include "oms/simulator.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "oms/analytics.hpp"

namespace oms {

namespace {

// MT19937 seeded and consumed like CPython's random.seed(n)/random()/randint()/choice(),
// so the demo reproduces the original Python demo's order flow exactly.
class PyRandom {
public:
    explicit PyRandom(std::uint32_t seed) {
        init_genrand(19650218u);
        std::size_t i = 1, k = N;  // init_by_array with the single key [seed]
        for (; k; --k) {
            mt_[i] = (mt_[i] ^ ((mt_[i - 1] ^ (mt_[i - 1] >> 30)) * 1664525u)) + seed;
            if (++i >= N) { mt_[0] = mt_[N - 1]; i = 1; }
        }
        for (k = N - 1; k; --k) {
            mt_[i] = (mt_[i] ^ ((mt_[i - 1] ^ (mt_[i - 1] >> 30)) * 1566083941u)) - std::uint32_t(i);
            if (++i >= N) { mt_[0] = mt_[N - 1]; i = 1; }
        }
        mt_[0] = 0x80000000u;
    }
    double random() {
        const std::uint32_t a = next() >> 5, b = next() >> 6;
        return (a * 67108864.0 + b) / 9007199254740992.0;
    }
    double uniform(double a, double b) { return a + (b - a) * random(); }
    int randint(int a, int b) { return a + int(below(std::uint32_t(b - a + 1))); }
    std::uint32_t below(std::uint32_t n) {
        int bits = 0;
        for (std::uint32_t m = n; m; m >>= 1) ++bits;
        std::uint32_t r;
        do r = next() >> (32 - bits); while (r >= n);
        return r;
    }

private:
    static constexpr std::size_t N = 624;
    void init_genrand(std::uint32_t s) {
        mt_[0] = s;
        for (std::size_t i = 1; i < N; ++i) mt_[i] = 1812433253u * (mt_[i - 1] ^ (mt_[i - 1] >> 30)) + std::uint32_t(i);
    }
    std::uint32_t next() {
        if (idx_ >= N) {
            for (std::size_t i = 0; i < N; ++i) {
                const std::uint32_t y = (mt_[i] & 0x80000000u) | (mt_[(i + 1) % N] & 0x7fffffffu);
                mt_[i] = mt_[(i + 397) % N] ^ (y >> 1) ^ ((y & 1) ? 0x9908b0dfu : 0u);
            }
            idx_ = 0;
        }
        std::uint32_t y = mt_[idx_++];
        y ^= y >> 11;
        y ^= (y << 7) & 0x9d2c5680u;
        y ^= (y << 15) & 0xefc60000u;
        return y ^ (y >> 18);
    }
    std::uint32_t mt_[N];
    std::size_t idx_ = N;
};

double round2(double x) {  // Python's round(x, 2)
    char b[64];
    std::snprintf(b, sizeof b, "%.2f", x);
    return std::strtod(b, nullptr);
}

// Argument parsing with Python's error messages, so bad input reports the same way.
double parse_double(const std::string& s) {
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (s.empty() || *end || std::isnan(v) || std::isinf(v))
        throw std::invalid_argument("could not convert string to float: '" + s + "'");
    return v;
}
long long parse_int(const std::string& s) {
    char* end = nullptr;
    const long long v = std::strtoll(s.c_str(), &end, 10);
    if (s.empty() || *end) throw std::invalid_argument("invalid literal for int() with base 10: '" + s + "'");
    return v;
}

const char* const HELP =
    "\nCommands\n────────\n"
    "  add  <strike> <expiry_months> <call|put>   Add a new contract\n"
    "  buy  <symbol>  <price>  <qty>              Submit a buy  limit order\n"
    "  sell <symbol>  <price>  <qty>              Submit a sell limit order\n"
    "  cancel <order_id>                          Cancel an open order\n"
    "  book <symbol>                              Show order book depth\n"
    "  chain                                      Show full option chain\n"
    "  spot <price>                               Update underlying spot price\n"
    "  plot <symbol>                              Plot session analytics\n"
    "  trades [symbol]                            List all trades\n"
    "  help                                       Show this message\n"
    "  quit                                       Exit\n\n"
    "Example session\n───────────────\n"
    "  add 100 12 call          → lists contract AAPL100C12M\n"
    "  buy  AAPL100C12M 10.50 5\n"
    "  sell AAPL100C12M 10.45 3\n"
    "  book AAPL100C12M\n"
    "  plot AAPL100C12M\n";

const char* const PLOT_FILE = "market_analytics.svg";

void plot(const OptionsMarket& m, const std::string& symbol) {
    const ContractBook* b = m.book(symbol);
    if (!b || !write_analytics_svg(*b, m.rate(), m.sigma(), PLOT_FILE)) std::fprintf(m.out(), "  No trades to plot.\n");
    else std::fprintf(m.out(), "  Saved: %s\n", PLOT_FILE);
}

void print_trades(const OptionsMarket& m, const ContractBook& b) {
    if (b.trades().empty()) return;
    std::fprintf(m.out(), "\n  Trades for %s:\n", b.symbol().c_str());
    for (const Trade& t : b.trades())
        std::fprintf(m.out(), "    #%u×#%u  %ux @ $%.3f  FV=$%.3f  edge=%+.4f\n", t.buy_id, t.sell_id, t.qty, t.price,
                     t.fair_value, t.edge());
}

// Returns false on quit.
bool dispatch(OptionsMarket& m, const std::vector<std::string>& p, const std::string& raw) {
    std::string cmd = p[0];
    std::transform(cmd.begin(), cmd.end(), cmd.begin(), [](unsigned char c) { return std::tolower(c); });
    std::FILE* out = m.out();
    const std::size_t n = p.size();

    if (cmd == "quit" || cmd == "exit" || cmd == "q") { std::fprintf(out, "  Goodbye.\n"); return false; }
    if (cmd == "help") std::fprintf(out, "%s\n", HELP);
    else if (cmd == "add" && n == 4) {
        std::string opt = p[3];
        std::transform(opt.begin(), opt.end(), opt.begin(), [](unsigned char c) { return std::tolower(c); });
        const ContractBook& b = m.add_contract(parse_double(p[1]), parse_double(p[2]) / 12, opt);
        std::fprintf(out, "  Added %s  FV=$%.3f\n", b.symbol().c_str(), b.fair_value(m.spot(), m.rate(), m.sigma()));
    } else if ((cmd == "buy" || cmd == "sell") && n == 4) {
        const double price = parse_double(p[2]);
        const long long qty = parse_int(p[3]);
        if (qty <= 0 || qty > 0xffffffffLL) throw std::invalid_argument("quantity must be between 1 and 4294967295");
        m.submit_order(p[1], cmd == "buy" ? Side::Buy : Side::Sell, price, Qty(qty));
    } else if (cmd == "cancel" && n == 2) {
        const long long id = parse_int(p[1]);
        if (id > 0 && id <= 0xffffffffLL && m.cancel(OrderId(id))) std::fprintf(out, "  Cancelled order #%lld\n", id);
        else std::fprintf(out, "  Order #%lld not found or already filled.\n", id);
    } else if (cmd == "book" && n == 2) m.show_book(p[1]);
    else if (cmd == "chain") m.show_chain();
    else if (cmd == "spot" && n == 2) m.update_spot(parse_double(p[1]));
    else if (cmd == "plot" && n == 2) plot(m, p[1]);
    else if (cmd == "trades") {
        const ContractBook* one = n > 1 ? m.book(p[1]) : nullptr;
        if (one) print_trades(m, *one);
        else for (const auto& b : m.books()) print_trades(m, *b);
    } else std::fprintf(out, "  Unknown command: '%s'  (type 'help')\n", raw.c_str());
    return true;
}

}  // namespace

void run_cli(OptionsMarket& m, std::FILE* in) {
    std::FILE* out = m.out();
    std::fprintf(out, "\n  Options Market Simulator — %s\n", m.underlying().c_str());
    std::fprintf(out, "  Spot=$%.2f  σ=%.0f%%  r=%.0f%%\n", m.spot(), m.sigma() * 100, m.rate() * 100);
    std::fprintf(out, "  Type 'help' for commands.\n\n");

    std::string line;
    for (;;) {
        std::fprintf(out, ">>> ");
        std::fflush(out);
        line.clear();
        int c;
        while ((c = std::fgetc(in)) != EOF && c != '\n') line += char(c);
        if (c == EOF && line.empty()) { std::fprintf(out, "\n  Goodbye.\n"); return; }
        std::istringstream ss(line);
        std::vector<std::string> parts;
        for (std::string w; ss >> w;) parts.push_back(w);
        if (parts.empty()) continue;
        const char* ws = " \t\r";
        std::string raw = line.substr(line.find_first_not_of(ws));
        raw.erase(raw.find_last_not_of(ws) + 1);
        try {
            if (!dispatch(m, parts, raw)) return;
        } catch (const std::invalid_argument& e) {
            std::fprintf(out, "  [!] Invalid argument: %s  (type 'help')\n", e.what());
        }
    }
}

void run_demo(std::FILE* out) {
    const std::string dbl = [] { std::string s; for (int i = 0; i < 58; ++i) s += "═"; return s; }();
    std::fprintf(out, "\n%s\n  OPTIONS MARKET SIMULATOR — Automated Demo\n%s\n", dbl.c_str(), dbl.c_str());

    PyRandom rng(42);
    OptionsMarket m("AAPL", 150.0, 0.05, 0.20, out);
    const ContractBook& c1 = m.add_contract(150, 0.5, "call");  // 6-month ATM call
    const ContractBook& c2 = m.add_contract(142, 0.5, "put");   // 6-month OTM put
    const double fv1 = c1.fair_value(m.spot(), m.rate(), m.sigma());
    std::fprintf(out, "\n  Listed contracts:\n");
    std::fprintf(out, "    %s  FV=$%.3f\n", c1.symbol().c_str(), fv1);
    std::fprintf(out, "    %s  FV=$%.3f\n", c2.symbol().c_str(), c2.fair_value(m.spot(), m.rate(), m.sigma()));
    m.show_chain();

    const std::string sym = c1.symbol();
    std::fprintf(out, "\n  Seeding order book for %s (FV=$%.3f)...\n", sym.c_str(), fv1);
    for (int i = 0; i < 8; ++i) {
        const double bid = round2(fv1 - rng.uniform(0.05, 0.40)), ask = round2(fv1 + rng.uniform(0.05, 0.40));
        const Qty qty = Qty(rng.randint(1, 5));
        m.submit_order(sym, Side::Buy, bid, qty, false);
        m.submit_order(sym, Side::Sell, ask, qty, false);
    }
    m.show_book(sym);

    std::fprintf(out, "\n  Submitting 30 orders (some will cross and trade)...\n");
    for (int i = 0; i < 30; ++i) {
        const Side side = rng.below(2) == 0 ? Side::Buy : Side::Sell;
        const double price = round2(fv1 + rng.uniform(-0.30, 0.30));
        m.submit_order(sym, side, price, Qty(rng.randint(1, 4)));
    }
    m.show_book(sym);

    std::fprintf(out, "\n  Spot moves: $150 → $155 (+3.3%%)\n");
    m.update_spot(155.0);
    m.show_chain();

    const SessionStats s = session_stats(m.book(sym)->trades());
    if (s.n) {
        std::fprintf(out, "\n  Session summary for %s:\n", sym.c_str());
        std::fprintf(out, "    Trades executed : %zu\n    Total volume    : %llu contracts\n", s.n, s.volume);
        std::fprintf(out, "    Mean edge       : %+.4f\n    Max edge        : %+.4f\n    Min edge        : %+.4f\n",
                     s.mean_edge, s.max_edge, s.min_edge);
        std::fprintf(out, "    Trades above FV : %.0f%%\n", s.pct_above_fv);
    }
    std::fprintf(out, "\n  Generating analytics plots...\n");
    plot(m, sym);
    std::fprintf(out, "\n  Demo complete.\n");
}

}  // namespace oms
