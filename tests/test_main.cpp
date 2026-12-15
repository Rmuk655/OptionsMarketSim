// Small assert-based runner (GoogleTest/Catch2 are not available offline).
#include <cmath>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>
#include <sstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "oms/order_book.hpp"
#include "oms/pricing.hpp"
#include "oms/simulator.hpp"
#include "oms/spsc_queue.hpp"
#ifdef __linux__
#include "../bench/net_client.hpp"
#endif

using namespace oms;

static int g_fail = 0, g_checks = 0;
#define CHECK(c)                                                                  \
    do {                                                                          \
        ++g_checks;                                                               \
        if (!(c)) { ++g_fail; std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } \
    } while (0)

struct Rec {
    std::vector<Fill> v;
    void operator()(const Fill& f) { v.push_back(f); }
};

static Config small_cfg(SelfMatch sm = SelfMatch::Allow) {
    Config c; c.max_price = 1000; c.max_live = 64; c.max_ids = 1024; c.self_match = sm;
    return c;
}

static void empty_book() {
    OrderBook b(small_cfg());
    Rec r;
    CHECK(!b.has_bid() && !b.has_ask());
    CHECK(!b.cancel(1));
    CHECK(!b.cancel(0));
    auto m = b.market(Side::Buy, 5, 0, r);
    CHECK(m.filled == 0 && m.resting == 0 && r.v.empty());
    auto m2 = b.market(Side::Sell, 5, 0, r);
    CHECK(m2.filled == 0 && r.v.empty());
    CHECK(b.live_orders() == 0);
}

static void price_time_priority() {
    OrderBook b(small_cfg());
    Rec r;
    auto s1 = b.limit(Side::Sell, 100, 5, 0, r);  // earliest at 100
    auto s2 = b.limit(Side::Sell, 100, 5, 0, r);
    auto s3 = b.limit(Side::Sell, 99, 5, 0, r);   // better price, later
    CHECK(r.v.empty());
    auto buy = b.limit(Side::Buy, 100, 12, 0, r);
    CHECK(buy.filled == 12 && buy.resting == 0);
    CHECK(r.v.size() == 3);
    // price first (99), then FIFO at 100
    CHECK(r.v[0].sell_id == s3.id && r.v[0].price == 99 && r.v[0].qty == 5);
    CHECK(r.v[1].sell_id == s1.id && r.v[1].price == 100 && r.v[1].qty == 5);
    CHECK(r.v[2].sell_id == s2.id && r.v[2].qty == 2);
    CHECK(b.qty_at(Side::Sell, 100) == 3);
    CHECK(b.best_ask() == 100);
    // mirror: bids
    OrderBook c(small_cfg());
    Rec q;
    auto b1 = c.limit(Side::Buy, 50, 4, 0, q);
    auto b2 = c.limit(Side::Buy, 51, 4, 0, q);
    auto b3 = c.limit(Side::Buy, 50, 4, 0, q);
    c.limit(Side::Sell, 50, 10, 0, q);
    CHECK(q.v.size() == 3);
    CHECK(q.v[0].buy_id == b2.id && q.v[1].buy_id == b1.id && q.v[2].buy_id == b3.id);
    CHECK(q.v[2].qty == 2);
}

static void partial_fills_and_rest() {
    OrderBook b(small_cfg());
    Rec r;
    b.limit(Side::Sell, 100, 3, 0, r);
    auto buy = b.limit(Side::Buy, 101, 10, 0, r);
    CHECK(buy.filled == 3 && buy.resting == 7);
    CHECK(r.v.size() == 1 && r.v[0].price == 100);  // resting order's price
    CHECK(b.best_bid() == 101 && b.qty_at(Side::Buy, 101) == 7);
    CHECK(!b.has_ask());
    // resting partial is filled again later at the bid's price
    Rec r2;
    auto sell = b.limit(Side::Sell, 90, 4, 0, r2);
    CHECK(sell.filled == 4 && r2.v.size() == 1 && r2.v[0].price == 101);
    CHECK(b.qty_at(Side::Buy, 101) == 3);
    // sweep multiple levels
    OrderBook c(small_cfg());
    Rec r3;
    c.limit(Side::Sell, 10, 1, 0, r3);
    c.limit(Side::Sell, 11, 1, 0, r3);
    c.limit(Side::Sell, 12, 1, 0, r3);
    auto sw = c.limit(Side::Buy, 11, 5, 0, r3);
    CHECK(sw.filled == 2 && sw.resting == 3);
    CHECK(c.best_ask() == 12 && c.best_bid() == 11);
}

static void cancels() {
    OrderBook b(small_cfg());
    Rec r;
    auto a = b.limit(Side::Buy, 100, 5, 0, r);
    auto m = b.limit(Side::Buy, 100, 5, 0, r);
    auto z = b.limit(Side::Buy, 100, 5, 0, r);
    CHECK(b.cancel(m.id));          // middle of queue
    CHECK(!b.cancel(m.id));         // double cancel
    CHECK(b.qty_at(Side::Buy, 100) == 10);
    Rec r2;
    b.limit(Side::Sell, 100, 10, 0, r2);
    CHECK(r2.v.size() == 2 && r2.v[0].buy_id == a.id && r2.v[1].buy_id == z.id);
    CHECK(!b.cancel(a.id));         // already filled
    CHECK(b.live_orders() == 0 && !b.has_bid());
    // cancelling the best level moves best to the next level
    OrderBook c(small_cfg());
    Rec r3;
    auto hi = c.limit(Side::Sell, 20, 1, 0, r3);
    c.limit(Side::Sell, 25, 1, 0, r3);
    CHECK(c.best_ask() == 20);
    CHECK(c.cancel(hi.id));
    CHECK(c.best_ask() == 25);
    CHECK(!c.cancel(9999));
}

static void market_orders() {
    OrderBook b(small_cfg());
    Rec r;
    b.limit(Side::Sell, 100, 3, 0, r);
    b.limit(Side::Sell, 105, 3, 0, r);
    auto m = b.market(Side::Buy, 10, 0, r);
    CHECK(m.filled == 6 && m.resting == 0);   // remainder discarded, never rests
    CHECK(!b.has_bid() && !b.has_ask() && b.live_orders() == 0);
    CHECK(r.v.size() == 2 && r.v[0].price == 100 && r.v[1].price == 105);
    Rec r2;
    b.limit(Side::Buy, 7, 2, 0, r2);
    auto s = b.market(Side::Sell, 5, 0, r2);
    CHECK(s.filled == 2 && r2.v.size() == 1 && r2.v[0].price == 7);
}

static void self_match() {
    {   // Allow: same trader trades with itself
        OrderBook b(small_cfg(SelfMatch::Allow));
        Rec r;
        b.limit(Side::Sell, 100, 5, 7, r);
        auto buy = b.limit(Side::Buy, 100, 5, 7, r);
        CHECK(buy.filled == 5 && r.v.size() == 1);
    }
    {   // CancelResting: own resting order removed, next order matched
        OrderBook b(small_cfg(SelfMatch::CancelResting));
        Rec r;
        auto own = b.limit(Side::Sell, 100, 5, 7, r);
        auto other = b.limit(Side::Sell, 100, 5, 8, r);
        auto buy = b.limit(Side::Buy, 100, 5, 7, r);
        CHECK(buy.filled == 5 && r.v.size() == 1 && r.v[0].sell_id == other.id);
        CHECK(!b.cancel(own.id));
        CHECK(b.live_orders() == 0);
    }
    {   // only own liquidity: nothing trades, remainder rests, own order gone
        OrderBook b(small_cfg(SelfMatch::CancelResting));
        Rec r;
        b.limit(Side::Sell, 100, 5, 7, r);
        auto buy = b.limit(Side::Buy, 100, 5, 7, r);
        CHECK(buy.filled == 0 && buy.resting == 5 && r.v.empty());
        CHECK(!b.has_ask() && b.best_bid() == 100);
    }
    {   // anonymous trader 0 never self-matches
        OrderBook b(small_cfg(SelfMatch::CancelResting));
        Rec r;
        b.limit(Side::Sell, 100, 5, 0, r);
        auto buy = b.limit(Side::Buy, 100, 5, 0, r);
        CHECK(buy.filled == 5);
    }
}

static void limits_and_rejects() {
    Config c = small_cfg(); c.max_live = 2; c.max_ids = 6;
    OrderBook b(c);
    Rec r;
    CHECK(b.limit(Side::Buy, -1, 1, 0, r).status == Status::Rejected);
    CHECK(b.limit(Side::Buy, 1001, 1, 0, r).status == Status::Rejected);
    CHECK(b.limit(Side::Buy, 10, 0, 0, r).status == Status::Rejected);
    CHECK(b.last_id() == 0);  // rejected orders consume no id
    b.limit(Side::Buy, 10, 1, 0, r);
    b.limit(Side::Buy, 11, 1, 0, r);
    auto full = b.limit(Side::Buy, 12, 1, 0, r);  // pool of 2 is exhausted
    CHECK(full.status == Status::PoolFull && full.resting == 0);
    // slots are recycled after cancel
    CHECK(b.cancel(1));
    CHECK(b.limit(Side::Buy, 13, 1, 0, r).status == Status::Ok);
    // id space exhaustion
    OrderBook d(c);
    for (int i = 0; i < 6; ++i) d.limit(Side::Sell, 500, 1, 0, r);
    CHECK(d.limit(Side::Sell, 500, 1, 0, r).status == Status::Rejected);
}

static void pricing() {
    const double eps = 1e-9;
    CHECK(std::fabs(bs_price(100, 100, 0.5, 0.05, 0.2, OptType::Call) - 6.888728577680624) < eps);
    CHECK(std::fabs(bs_price(100, 110, 0.25, 0.05, 0.3, OptType::Put) - 11.477963733728544) < eps);
    Greeks g = bs_greeks(100, 100, 0.5, 0.05, 0.2, OptType::Call);
    CHECK(std::fabs(g.delta - 0.597609192061956) < 1e-7);
    CHECK(std::fabs(g.gamma - 0.027349612150509017) < 1e-7);
    CHECK(std::fabs(g.theta - (-0.022257105418958645)) < 1e-7);
    CHECK(std::fabs(g.vega - 0.2735753814461326) < 1e-7);
    CHECK(std::fabs(implied_vol(6.5, 100, 100, 0.5, 0.05, OptType::Call) - 0.18577686869236826) < 1e-6);
    CHECK(std::isnan(implied_vol(1000, 100, 100, 0.5, 0.05, OptType::Call)));
    CHECK(bs_price(100, 90, 0, 0.05, 0.2, OptType::Call) == 10.0);
    // round trip
    double p = bs_price(100, 105, 1.0, 0.03, 0.35, OptType::Put);
    CHECK(std::fabs(implied_vol(p, 100, 105, 1.0, 0.03, OptType::Put) - 0.35) < 1e-4);
}

// ---- golden files: outputs captured once from the original Python implementation ----
static std::string slurp(const std::string& name) {
    std::ifstream f(std::string(OMS_GOLDEN_DIR) + "/" + name, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

static std::string capture(const std::function<void(std::FILE*)>& run) {
    std::FILE* t = std::tmpfile();
    run(t);
    std::rewind(t);
    std::string s;
    for (int c; (c = std::fgetc(t)) != EOF;) s += char(c);
    std::fclose(t);
    return s;
}

// Limit/cancel streams replayed through the book must give the Python book's fills, line for line.
static void golden_streams() {
    for (int seed = 1; seed <= 3; ++seed) {
        std::istringstream in(slurp("stream_" + std::to_string(seed) + ".in"));
        OrderBook book;
        std::string got;
        auto on_fill = [&](const Fill& f) {
            got += std::to_string(f.buy_id) + " " + std::to_string(f.sell_id) + " " + std::to_string(f.price) + " " +
                    std::to_string(f.qty) + '\n';
        };
        char op, side;
        unsigned a, b;
        int price;
        while (in >> op) {
            if (op == 'L') { in >> side >> price >> b; book.limit(side == 'B' ? Side::Buy : Side::Sell, price, b, 0, on_fill); }
            else { in >> a; book.cancel(a); }
        }
        CHECK(!got.empty());
        CHECK(got == slurp("stream_" + std::to_string(seed) + ".out"));
    }
}

static void golden_demo() {
    CHECK(capture([](std::FILE* o) { run_demo(o); }) == slurp("demo.out"));
}

static void golden_session() {
    std::string text = slurp("session.in");
    std::FILE* in = std::tmpfile();
    std::fputs(text.c_str(), in);
    std::rewind(in);
    std::string got = capture([&](std::FILE* o) {
        OptionsMarket m("TSLA", 200.0, 0.05, 0.35, o);
        run_cli(m, in);
    });
    std::fclose(in);
    CHECK(got == slurp("session.out"));
}

// Market layer: ids are shared across contracts, cancel finds the right book, bad input is rejected.
static void market_layer() {
    std::FILE* sink = std::tmpfile();
    OptionsMarket m("XYZ", 100.0, 0.05, 0.2, sink);
    const std::string c = m.add_contract(100, 0.5, "call").symbol(), p = m.add_contract(90, 0.25, "put").symbol();
    CHECK(c == "XYZ100C6M" && p == "XYZ90P3M");
    m.submit_order(c, Side::Buy, 5.0, 3);
    m.submit_order(p, Side::Sell, 2.0, 2);
    auto t = m.submit_order(c, Side::Sell, 4.9, 1, false);  // global id 3
    CHECK(t.size() == 1 && t[0].buy_id == 1 && t[0].sell_id == 3 && t[0].price == 5.0);
    CHECK(m.cancel(2) && !m.cancel(2) && m.book(p)->best_ask() == std::nullopt);
    CHECK(m.cancel(1) && !m.cancel(3) && !m.cancel(0) && !m.cancel(99));
    bool threw = false;
    try { m.submit_order(c, Side::Buy, 1.0005, 1); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw);  // off the tick grid
    threw = false;
    try { m.add_contract(100, 0.5, "call"); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw);  // duplicate
    CHECK(m.submit_order("NOPE", Side::Buy, 1, 1).empty());
    std::fclose(sink);
}

static void spsc_queue() {
    // one thread: empty, full, wrap-around
    SpscQueue<int, 4> q;
    int v = -1;
    CHECK(!q.try_pop(v) && q.size() == 0);
    for (int i = 0; i < 4; ++i) CHECK(q.try_push(i));
    CHECK(!q.try_push(99) && q.size() == 4);
    for (int round = 0; round < 10; ++round) {  // indices pass the mask many times
        CHECK(q.try_pop(v) && v == round);
        CHECK(q.try_push(round + 4));
    }
    for (int i = 10; i < 14; ++i) CHECK(q.try_pop(v) && v == i);
    CHECK(!q.try_pop(v));
    // batched pop: returns what is there, in order, never more than asked
    int out[4] = {};
    CHECK(q.try_pop_n(out, 4) == 0);
    for (int i = 0; i < 3; ++i) CHECK(q.try_push(20 + i));
    CHECK(q.try_pop_n(out, 2) == 2 && out[0] == 20 && out[1] == 21);
    CHECK(q.try_pop_n(out, 4) == 1 && out[0] == 22 && q.size() == 0);

    // two threads: every message arrives once, in order (padded and unpadded)
    auto two_threads = [](auto& tq) {
        constexpr std::uint32_t n = 1000000;
        std::thread prod([&] {
            for (std::uint32_t i = 0; i < n; ++i) while (!tq.try_push(i)) {}
        });
        std::uint32_t expect = 0, got[7];
        bool in_order = true;
        while (expect < n) {  // alternate single and batched pops
            if (expect & 1) {
                std::size_t k = tq.try_pop_n(got, 7);
                for (std::size_t i = 0; i < k; ++i) in_order &= got[i] == expect++;
            } else if (tq.try_pop(got[0])) {
                in_order &= got[0] == expect++;
            }
        }
        prod.join();
        return in_order && tq.size() == 0;
    };
    auto padded = std::make_unique<SpscQueue<std::uint32_t, 256, true>>();
    auto shared = std::make_unique<SpscQueue<std::uint32_t, 256, false>>();
    CHECK(two_threads(*padded));
    CHECK(two_threads(*shared));
}

#ifdef __linux__
// Gateway over loopback with each backend: 4 connections, 3,000 orders,
// 8 in flight per connection. Every order acknowledged in order, journal equal
// to what was sent, book equal to a single-thread replay.
static void net_gateway() {
    const auto streams = oms::bench::make_wire_streams(4, 750, 3);
    auto run = [&](oms::net::Backend be) {
        oms::net::GatewayOptions opt;
        opt.backend = be;
        opt.expected_conns = 4;
        oms::net::Gateway g(opt);
        g.start();
        auto r = oms::bench::run_clients(g.port(), streams, 8, 2, {}, false);
        g.join();
        const char* why = "";
        CHECK(g.error().empty());
        CHECK(r.in_order && r.acks == 3000 && g.stats().acks == 3000 && g.stats().accepts == 4);
        CHECK(oms::bench::verify_gateway(g, streams, opt.book, &why));
        CHECK(g.state().applied == 3000 && g.state().fills > 0);
    };
    run(oms::net::Backend::Epoll);
    if (oms::net::uring_available()) run(oms::net::Backend::Uring);
    else std::printf("  (io_uring backend not built or not available: skipped)\n");
}
#endif

int main() {
    struct T { const char* n; void (*f)(); } tests[] = {
        {"empty_book", empty_book}, {"price_time_priority", price_time_priority},
        {"partial_fills_and_rest", partial_fills_and_rest}, {"cancels", cancels},
        {"market_orders", market_orders}, {"self_match", self_match},
        {"limits_and_rejects", limits_and_rejects}, {"pricing", pricing},
        {"market_layer", market_layer}, {"golden_streams", golden_streams},
        {"golden_demo", golden_demo}, {"golden_session", golden_session},
        {"spsc_queue", spsc_queue},
#ifdef __linux__
        {"net_gateway", net_gateway},
#endif
    };
    for (auto& t : tests) {
        int before = g_fail;
        t.f();
        std::printf("[%s] %s\n", g_fail == before ? " ok " : "FAIL", t.n);
    }
    std::printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
