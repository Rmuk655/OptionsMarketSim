// Seeded random order stream shared by the benchmarks.
#pragma once
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

#include "oms/order_book.hpp"

namespace oms::bench {

struct Rng {  // xorshift64*
    std::uint64_t s;
    explicit Rng(std::uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ull + 1) {}
    std::uint64_t next() {
        s ^= s >> 12; s ^= s << 25; s ^= s >> 27;
        return s * 0x2545F4914F6CDD1Dull;
    }
    std::uint32_t below(std::uint32_t n) { return std::uint32_t((next() >> 33) % n); }
};

enum class Op : std::uint8_t { Limit, Cancel, Market };
struct Event { Op op; Side side; Price price; Qty qty; OrderId id; };

constexpr Price kMid = 10000;

// 65% limit, 30% cancel (random earlier id; many already filled), 5% market.
inline std::vector<Event> make_stream(std::size_t n, std::uint64_t seed, OrderId& issued) {
    Rng rng(seed);
    std::vector<Event> ev;
    ev.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        std::uint32_t r = rng.below(100);
        if (r < 30 && issued > 0) {
            ev.push_back({Op::Cancel, Side::Buy, 0, 0, 1 + rng.below(issued)});
        } else if (r >= 95) {
            ev.push_back({Op::Market, rng.below(2) ? Side::Buy : Side::Sell, 0, 1 + rng.below(20), 0});
            ++issued;
        } else {
            // triangular price spread around the mid: sum of two uniforms in [0,50)
            Price p = kMid + Price(rng.below(50)) + Price(rng.below(50)) - 49;
            ev.push_back({Op::Limit, rng.below(2) ? Side::Buy : Side::Sell, p, 1 + rng.below(20), 0});
            ++issued;
        }
    }
    return ev;
}

struct Counters { std::uint64_t fills = 0, cancel_hit = 0, cancels = 0; };

inline void apply(OrderBook& b, const Event& e, Counters& c) {
    auto sink = [&c](const Fill&) { ++c.fills; };
    switch (e.op) {
        case Op::Limit:  b.limit(e.side, e.price, e.qty, 0, sink); break;
        case Op::Market: b.market(e.side, e.qty, 0, sink); break;
        case Op::Cancel: ++c.cancels; c.cancel_hit += b.cancel(e.id); break;
    }
}

inline std::string cpu_model() {
    std::ifstream f("/proc/cpuinfo");
    std::string line;
    while (std::getline(f, line))
        if (line.rfind("model name", 0) == 0) return line.substr(line.find(':') + 2);
    return "unknown";
}

template <class V>
double pct(const V& sorted, double p) {
    std::size_t i = std::size_t(p / 100.0 * double(sorted.size() - 1) + 0.5);
    return double(sorted[i]);
}

}  // namespace oms::bench
