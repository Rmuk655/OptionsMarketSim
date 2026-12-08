#include "oms/market.hpp"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <stdexcept>

namespace oms {

namespace {

std::string rep(const char* s, int n) {
    std::string r;
    for (int i = 0; i < n; ++i) r += s;
    return r;
}

std::string padl(const std::string& s, std::size_t w) { return s.size() >= w ? s : std::string(w - s.size(), ' ') + s; }

// Python's round(x, 4): correctly rounded decimal, then back to a double.
double round4(double x) {
    char b[64];
    std::snprintf(b, sizeof b, "%.4f", x);
    return std::strtod(b, nullptr);
}

double now_seconds() {
    using namespace std::chrono;
    return duration<double>(system_clock::now().time_since_epoch()).count();
}

}  // namespace

std::string contract_symbol(const std::string& underlying, const Contract& c) {
    return underlying + std::to_string(static_cast<int>(c.strike)) + (c.type == OptType::Call ? "C" : "P") +
           std::to_string(static_cast<int>(c.expiry * 12)) + "M";
}

// ───────────────────────────── ContractBook ─────────────────────────────

namespace {
Config book_config(const Contract& c, double spot, const MarketConfig& m) {
    Config cfg;
    const double top = m.band_multiple * std::max(spot, c.strike) * m.ticks_per_unit;
    if (!(top >= 1) || top > 2e9) throw std::invalid_argument("price band out of range");
    cfg.max_price = static_cast<Price>(top);
    cfg.max_live = m.max_live;
    cfg.max_ids = m.max_ids;
    cfg.self_match = SelfMatch::Allow;
    return cfg;
}
}  // namespace

ContractBook::ContractBook(const std::string& underlying, const Contract& spec, double spot, const MarketConfig& cfg)
    : symbol_(contract_symbol(underlying, spec)),
      spec_(spec),
      tpu_(cfg.ticks_per_unit),
      book_(book_config(spec, spot, cfg)),
      gids_(1, 0) {}

double ContractBook::fair_value(double spot, double r, double sigma) const {
    return bs_price(spot, spec_.strike, spec_.expiry, r, sigma, spec_.type);
}
Greeks ContractBook::greeks(double spot, double r, double sigma) const {
    return bs_greeks(spot, spec_.strike, spec_.expiry, r, sigma, spec_.type);
}

std::optional<double> ContractBook::best_bid() const {
    if (!book_.has_bid()) return std::nullopt;
    return book_.best_bid() / tpu_;
}
std::optional<double> ContractBook::best_ask() const {
    if (!book_.has_ask()) return std::nullopt;
    return book_.best_ask() / tpu_;
}
std::optional<double> ContractBook::spread() const {
    auto b = best_bid(), a = best_ask();
    if (!b || !a) return std::nullopt;
    return round4(*a - *b);
}
std::optional<double> ContractBook::mid() const {
    auto b = best_bid(), a = best_ask();
    if (!b || !a) return std::nullopt;
    return round4((*a + *b) / 2);
}

void ContractBook::depth(std::size_t levels, std::vector<DepthLevel>& bids, std::vector<DepthLevel>& asks) const {
    std::vector<std::pair<Price, Qty>> tmp(levels);
    bids.clear();
    asks.clear();
    std::size_t n = book_.depth(Side::Buy, levels, tmp.data());
    for (std::size_t i = 0; i < n; ++i) bids.push_back({tmp[i].first / tpu_, tmp[i].second});
    n = book_.depth(Side::Sell, levels, tmp.data());
    for (std::size_t i = 0; i < n; ++i) asks.push_back({tmp[i].first / tpu_, tmp[i].second});
}

Price ContractBook::to_ticks(double price) const {
    if (!std::isfinite(price) || price <= 0) throw std::invalid_argument("price must be positive");
    const double scaled = price * tpu_;
    const double rounded = std::nearbyint(scaled);
    if (std::fabs(scaled - rounded) > 1e-6 * std::max(1.0, std::fabs(scaled))) {
        char b[96];
        std::snprintf(b, sizeof b, "price %g is not a multiple of the tick size %g", price, 1.0 / tpu_);
        throw std::invalid_argument(b);
    }
    if (rounded > book_.max_price()) {
        char b[96];
        std::snprintf(b, sizeof b, "price %g is above this book's limit %g", price, book_.max_price() / tpu_);
        throw std::invalid_argument(b);
    }
    return static_cast<Price>(rounded);
}

Qty ContractBook::submit(OrderId gid, Side side, double price, Qty qty, double spot, double r, double sigma,
                         std::vector<Trade>& fresh) {
    if (qty == 0) throw std::invalid_argument("quantity must be positive");
    const Price ticks = to_ticks(price);
    gids_.push_back(gid);  // local id == gids_.size()-1; set before matching so fills can be translated
    const double fv = fair_value(spot, r, sigma);
    const double now = now_seconds();
    auto on_fill = [&](const Fill& f) {
        Trade t;
        t.buy_id = gids_[f.buy_id];
        t.sell_id = gids_[f.sell_id];
        t.price = f.price / tpu_;
        t.qty = f.qty;
        t.timestamp = now;
        t.fair_value = fv;
        t.spot_at_trade = spot;
        trades_.push_back(t);
        fresh.push_back(t);
    };
    const Result res = book_.limit(side, ticks, qty, 0, on_fill);
    if (res.status == Status::Rejected) {
        gids_.pop_back();
        throw std::invalid_argument("this contract has accepted its maximum number of orders");
    }
    return res.status == Status::PoolFull ? qty - res.filled : 0;
}

void ContractBook::display(std::FILE* out, double spot, double r, double sigma) const {
    const double fv = fair_value(spot, r, sigma);
    const Greeks g = greeks(spot, r, sigma);
    std::vector<DepthLevel> bids, asks;
    depth(5, bids, asks);
    const std::string line = rep("─", 52);

    std::fprintf(out, "\n%s\n", line.c_str());
    std::fprintf(out, "  %s  |  Spot=$%.2f  Fair Value=$%.3f  σ=%.0f%%\n", symbol_.c_str(), spot, fv, sigma * 100);
    std::fprintf(out, "  Δ=%+.3f  Γ=%.4f  θ=%+.4f/day  ν=%.4f/1%%\n", g.delta, g.gamma, g.theta, g.vega);
    std::fprintf(out, "%s\n", line.c_str());
    std::fprintf(out, "  %8s  %8s  %7s\n", "ASK QTY", "PRICE", "vs FV");
    std::fprintf(out, "  %s  %s  %s\n", rep("─", 8).c_str(), rep("─", 8).c_str(), rep("─", 7).c_str());
    for (auto it = asks.rbegin(); it != asks.rend(); ++it)
        std::fprintf(out, "  %8u  %8.3f  %+7.3f\n", it->qty, it->price, it->price - fv);
    auto sp = spread();
    if (best_ask() && best_bid()) std::fprintf(out, "  %8s  %8s  %7.3f\n", "", "SPREAD", sp.value_or(0.0));
    for (const auto& l : bids) std::fprintf(out, "  %8u  %8.3f  %+7.3f\n", l.qty, l.price, l.price - fv);
    std::fprintf(out, "  %8s  %8s  %7s\n", "BID QTY", "PRICE", "vs FV");
    if (!trades_.empty()) {
        const Trade& last = trades_.back();
        std::fprintf(out, "\n  Last trade: %ux @ $%.3f  (edge vs FV: %+.3f)\n", last.qty, last.price, last.edge());
    }
    unsigned long long vol = 0;
    for (const auto& t : trades_) vol += t.qty;
    std::fprintf(out, "  Total trades: %zu  Total volume: %llu\n", trades_.size(), vol);
    std::fprintf(out, "%s\n", line.c_str());
}

// ───────────────────────────── OptionsMarket ─────────────────────────────

OptionsMarket::OptionsMarket(std::string underlying, double spot, double r, double sigma, std::FILE* out,
                             MarketConfig cfg)
    : underlying_(std::move(underlying)), spot_(spot), r_(r), sigma_(sigma), out_(out), cfg_(cfg), owners_(1) {
    if (!(spot > 0) || !std::isfinite(spot)) throw std::invalid_argument("spot must be positive");
    if (!(sigma > 0) || !std::isfinite(sigma)) throw std::invalid_argument("sigma must be positive");
}

const ContractBook& OptionsMarket::add_contract(double strike, double expiry_years, const std::string& opt_type) {
    if (opt_type != "call" && opt_type != "put")
        throw std::invalid_argument("option type must be 'call' or 'put', got '" + opt_type + "'");
    if (!(strike > 0) || !std::isfinite(strike)) throw std::invalid_argument("strike must be positive");
    if (!std::isfinite(expiry_years)) throw std::invalid_argument("expiry must be finite");
    Contract c{strike, expiry_years, opt_type == "call" ? OptType::Call : OptType::Put};
    auto b = std::make_unique<ContractBook>(underlying_, c, spot_, cfg_);
    if (index_.count(b->symbol())) throw std::invalid_argument("contract " + b->symbol() + " is already listed");
    index_[b->symbol()] = books_.size();
    books_.push_back(std::move(b));
    return *books_.back();
}

const ContractBook* OptionsMarket::book(const std::string& symbol) const {
    auto it = index_.find(symbol);
    return it == index_.end() ? nullptr : books_[it->second].get();
}

std::vector<Trade> OptionsMarket::submit_order(const std::string& symbol, Side side, double price, Qty qty,
                                               bool verbose) {
    auto it = index_.find(symbol);
    if (it == index_.end()) {
        std::fprintf(out_, "  [!] Unknown contract: %s\n", symbol.c_str());
        return {};
    }
    ContractBook& b = *books_[it->second];
    const OrderId gid = static_cast<OrderId>(owners_.size());
    std::vector<Trade> fresh;
    const Qty dropped = b.submit(gid, side, price, qty, spot_, r_, sigma_, fresh);
    owners_.push_back({static_cast<std::uint32_t>(it->second), static_cast<OrderId>(b.gids_.size() - 1)});
    if (verbose) {
        for (const Trade& t : fresh) {
            const double iv = implied_vol(t.price, spot_, b.spec().strike, b.spec().expiry, r_, b.spec().type);
            if (!std::isnan(iv))
                std::fprintf(out_, "  ✓ TRADE  %ux %s @ $%.3f  FV=$%.3f  edge=%+.3f  IV=%.1f%%\n", t.qty,
                             symbol.c_str(), t.price, t.fair_value, t.edge(), iv * 100);
            else
                std::fprintf(out_, "  ✓ TRADE  %ux %s @ $%.3f  FV=$%.3f  edge=%+.3f\n", t.qty, symbol.c_str(),
                             t.price, t.fair_value, t.edge());
        }
    }
    if (dropped)
        std::fprintf(out_, "  [!] book full: %u contracts of order #%u could not rest\n", dropped, gid);
    return fresh;
}

bool OptionsMarket::cancel(OrderId id) {
    if (id == 0 || id >= owners_.size()) return false;
    const Owner& o = owners_[id];
    return books_[o.book]->cancel_local(o.local);
}

void OptionsMarket::update_spot(double new_spot) {
    if (!(new_spot > 0) || !std::isfinite(new_spot)) throw std::invalid_argument("spot must be positive");
    spot_ = new_spot;
    std::fprintf(out_, "  Spot updated → $%.2f\n", new_spot);
}

void OptionsMarket::show_book(const std::string& symbol) const {
    const ContractBook* b = book(symbol);
    if (b) b->display(out_, spot_, r_, sigma_);
    else std::fprintf(out_, "  [!] Unknown contract: %s\n", symbol.c_str());
}

void OptionsMarket::show_chain() const {
    const std::string dbl = rep("═", 68);
    std::fprintf(out_, "\n%s\n", dbl.c_str());
    std::fprintf(out_, "  OPTION CHAIN — %s  Spot=$%.2f  σ=%.0f%%  r=%.0f%%\n", underlying_.c_str(), spot_,
                 sigma_ * 100, r_ * 100);
    std::fprintf(out_, "%s\n", dbl.c_str());
    std::fprintf(out_, "  %-16s %7s %7s %7s %7s %7s %8s\n", "SYMBOL", "FV", "BID", "ASK", "SPREAD", "DELTA", "THETA");
    std::fprintf(out_, "  %s %s %s %s %s %s %s\n", rep("─", 16).c_str(), rep("─", 7).c_str(), rep("─", 7).c_str(),
                 rep("─", 7).c_str(), rep("─", 7).c_str(), rep("─", 7).c_str(), rep("─", 8).c_str());
    for (const auto& b : books_) {
        const double fv = b->fair_value(spot_, r_, sigma_);
        const Greeks g = b->greeks(spot_, r_, sigma_);
        char t[48];
        auto bb = b->best_bid(), ba = b->best_ask(), sp = b->spread();
        std::string sbb = "  ---", sba = "  ---", ssp = "  ---";
        if (bb) { std::snprintf(t, sizeof t, "$%.3f", *bb); sbb = t; }
        if (ba) { std::snprintf(t, sizeof t, "$%.3f", *ba); sba = t; }
        if (sp) { std::snprintf(t, sizeof t, "%.3f", *sp); ssp = t; }
        std::fprintf(out_, "  %-16s $%6.3f %s %s %s %+7.3f %+8.5f\n", b->symbol().c_str(), fv, padl(sbb, 7).c_str(),
                     padl(sba, 7).c_str(), padl(ssp, 7).c_str(), g.delta, g.theta);
    }
    std::fprintf(out_, "%s\n", dbl.c_str());
}

}  // namespace oms
