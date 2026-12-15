// Latency / throughput benchmark over a seeded random order stream.
// Single-threaded. See bench_spsc.cpp for the threaded pipeline.
// usage: oms_bench [n_ops=2000000] [warmup=200000] [seed=1]
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "stream.hpp"

#ifndef OMS_BUILD_FLAGS
#define OMS_BUILD_FLAGS "unknown"
#endif

using namespace oms;
using namespace oms::bench;
using Clock = std::chrono::steady_clock;

int main(int argc, char** argv) {
    std::size_t n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 2000000;
    std::size_t warm = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 200000;
    std::uint64_t seed = argc > 3 ? std::strtoull(argv[3], nullptr, 10) : 1;

    OrderId issued = 0;
    std::vector<Event> warm_ev = make_stream(warm, seed, issued);
    std::vector<Event> ev = make_stream(n, seed + 1000, issued);

    Config cfg;
    cfg.max_live = 1u << 21;
    cfg.max_ids = 1u << 23;

    // timer overhead: back-to-back now() calls
    std::vector<std::uint32_t> ov(100000);
    for (auto& x : ov) {
        auto a = Clock::now(), b = Clock::now();
        x = std::uint32_t(std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
    }
    std::sort(ov.begin(), ov.end());

    // ---- per-order latency pass
    OrderBook b1(cfg);
    Counters c1;
    for (const Event& e : warm_ev) apply(b1, e, c1);
    std::vector<std::uint32_t> lat(n);
    for (std::size_t i = 0; i < n; ++i) {
        auto t0 = Clock::now();
        apply(b1, ev[i], c1);
        auto t1 = Clock::now();
        lat[i] = std::uint32_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    }
    // per-op-type latency (before the global sort destroys the index mapping)
    std::vector<std::uint32_t> by_type[3];
    for (std::size_t i = 0; i < n; ++i) by_type[int(ev[i].op)].push_back(lat[i]);
    for (auto& v : by_type) std::sort(v.begin(), v.end());
    std::sort(lat.begin(), lat.end());
    std::uint32_t live_end = b1.live_orders();

    // ---- throughput pass (no per-op timing)
    OrderBook b2(cfg);
    Counters c2;
    for (const Event& e : warm_ev) apply(b2, e, c2);
    c2 = Counters{};
    auto t0 = Clock::now();
    for (const Event& e : ev) apply(b2, e, c2);
    auto t1 = Clock::now();
    double secs = std::chrono::duration<double>(t1 - t0).count();

    std::printf("oms_bench\n");
    std::printf("  hardware      : %s\n", cpu_model().c_str());
    std::printf("  compiler      : %s\n", __VERSION__);
    std::printf("  flags         : %s\n", OMS_BUILD_FLAGS);
    std::printf("  cpu frequency : not pinned (governor not controllable here)\n");
    std::printf("  stream        : seed %llu, warm-up %zu ops, measured %zu ops\n",
                (unsigned long long)seed, warm, n);
    std::printf("  mix           : 65%% limit, 30%% cancel (hit rate %.1f%%), 5%% market\n",
                100.0 * double(c1.cancel_hit) / double(std::max<std::uint64_t>(c1.cancels, 1)));
    std::printf("  fills (total) : %llu, resting orders at end: %u\n",
                (unsigned long long)c1.fills, live_end);
    std::printf("  timer overhead: p50 %.0f ns (now()-now(), NOT subtracted below)\n", pct(ov, 50));
    std::printf("  latency ns    : p50 %.0f  p99 %.0f  p99.9 %.0f  max %u\n", pct(lat, 50),
                pct(lat, 99), pct(lat, 99.9), lat.back());
    const char* names[3] = {"limit ", "cancel", "market"};
    for (int t = 0; t < 3; ++t)
        if (!by_type[t].empty())
            std::printf("    %s       : n=%zu  p50 %.0f  p99 %.0f  p99.9 %.0f ns\n", names[t],
                        by_type[t].size(), pct(by_type[t], 50), pct(by_type[t], 99),
                        pct(by_type[t], 99.9));
    std::printf("  throughput    : %.2f M orders/s (%zu ops in %.3f s, no per-op timing)\n",
                double(n) / secs / 1e6, n, secs);
    return 0;
}
