// Threaded pipeline benchmark: a gateway thread feeds orders to the matching
// thread through a queue. The book itself stays single-threaded (one owner),
// which is how real matching engines scale: one thread per book, queues between.
//
// Sections:
//   1. core-to-core round trip: ping-pong over two queues, padded vs unpadded
//      (false sharing) vs mutex.
//   2. queue-only throughput: 64-bit messages, no work on either side.
//   3. false sharing in isolation: two threads, two counters, one line vs two.
//   4. pipeline: gateway -> queue -> OrderBook, vs the same work on one thread,
//      with no gateway work and with a per-order risk-check stand-in. The
//      threaded runs must end in the same book state as the single-thread run.
//
// usage: oms_bench_mt [n_ops=2000000] [seed=1] [producer_cpu=-1] [consumer_cpu=-1] [gateway_rounds=32]
#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#endif

#include "oms/spsc_queue.hpp"
#include "stream.hpp"

using namespace oms;
using namespace oms::bench;
using Clock = std::chrono::steady_clock;

namespace {

int g_cpu[2] = {-1, -1};  // producer, consumer

void pin(int which) {
#ifdef __linux__
    if (g_cpu[which] < 0) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(g_cpu[which], &set);
    pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
#else
    (void)which;
#endif
}

inline void cpu_relax() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}

// Same interface as SpscQueue, guarded by a mutex: the baseline a lock-free
// queue has to beat. Bounded so a fast producer cannot grow it without limit.
template <class T, std::size_t Capacity>
class MutexQueue {
public:
    bool try_push(const T& v) {
        std::lock_guard<std::mutex> g(m_);
        if (q_.size() == Capacity) return false;
        q_.push_back(v);
        return true;
    }
    bool try_pop(T& out) {
        std::lock_guard<std::mutex> g(m_);
        if (q_.empty()) return false;
        out = q_.front();
        q_.pop_front();
        return true;
    }
private:
    std::mutex m_;
    std::deque<T> q_;
};

template <class Q, class T> inline void push(Q& q, const T& v) { while (!q.try_push(v)) cpu_relax(); }
template <class Q, class T> inline void pop(Q& q, T& v)        { while (!q.try_pop(v)) cpu_relax(); }

// ---- 1. round trip
template <class Q>
std::vector<std::uint32_t> ping_pong(std::size_t iters) {
    auto ping = std::make_unique<Q>(), pong = std::make_unique<Q>();
    std::vector<std::uint32_t> rtt(iters);
    std::thread echo([&] {
        pin(1);
        std::uint64_t v;
        for (std::size_t i = 0; i < iters; ++i) { pop(*ping, v); push(*pong, v); }
    });
    pin(0);
    std::uint64_t v;
    for (std::size_t i = 0; i < iters; ++i) {
        auto t0 = Clock::now();
        push(*ping, std::uint64_t(i));
        pop(*pong, v);
        rtt[i] = std::uint32_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
    }
    echo.join();
    std::sort(rtt.begin(), rtt.end());
    return rtt;
}

// ---- 2. queue-only throughput (M msgs/s)
template <class Q>
double queue_throughput(std::size_t n) {
    auto q = std::make_unique<Q>();
    std::uint64_t sum = 0;
    auto t0 = Clock::now();
    std::thread cons([&] {
        pin(1);
        std::uint64_t v, s = 0;
        for (std::size_t i = 0; i < n; ++i) { pop(*q, v); s += v; }
        sum = s;
    });
    pin(0);
    for (std::size_t i = 0; i < n; ++i) push(*q, std::uint64_t(i));
    cons.join();
    double secs = std::chrono::duration<double>(Clock::now() - t0).count();
    if (sum != std::uint64_t(n) * (n - 1) / 2) std::printf("  !! queue lost or reordered messages\n");
    return double(n) / secs / 1e6;
}

// ---- 3. pipeline
struct BookState {
    std::uint64_t fills = 0;
    Price bid = 0, ask = 0;
    std::uint32_t live = 0;
    bool operator==(const BookState& o) const {
        return fills == o.fills && bid == o.bid && ask == o.ask && live == o.live;
    }
};

BookState snapshot(const OrderBook& b, const Counters& c) {
    return {c.fills, b.best_bid(), b.best_ask(), b.live_orders()};
}

Config book_cfg() {
    Config cfg;
    cfg.max_live = 1u << 21;
    cfg.max_ids = 1u << 23;
    return cfg;
}

// Stand-in for gateway work done per order before matching (decode, risk
// checks): `rounds` rounds of integer mixing. Result kept so it is not elided.
inline std::uint64_t risk_check(const Event& e, int rounds) {
    std::uint64_t h = (std::uint64_t(e.price) << 32) ^ e.qty ^ (std::uint64_t(e.id) << 7);
    for (int r = 0; r < rounds; ++r) { h ^= h >> 31; h *= 0x7FB5D329728EA185ull; h ^= h >> 27; }
    return h;
}

double single_thread(const std::vector<Event>& ev, int rounds, BookState& st, std::uint64_t& chk) {
    auto b = std::make_unique<OrderBook>(book_cfg());
    Counters c;
    std::uint64_t h = 0;
    auto t0 = Clock::now();
    for (const Event& e : ev) { h += risk_check(e, rounds); apply(*b, e, c); }
    double secs = std::chrono::duration<double>(Clock::now() - t0).count();
    st = snapshot(*b, c);
    chk = h;
    return double(ev.size()) / secs / 1e6;
}

template <class Q, std::size_t Batch = 1>
double pipeline(const std::vector<Event>& ev, int rounds, BookState& st, std::uint64_t& chk) {
    auto q = std::make_unique<Q>();
    auto b = std::make_unique<OrderBook>(book_cfg());  // built before the clock starts
    Counters c;
    std::uint64_t h = 0;
    auto t0 = Clock::now();
    std::thread engine([&] {
        pin(1);
        if constexpr (Batch == 1) {
            Event e;
            for (std::size_t i = 0; i < ev.size(); ++i) { pop(*q, e); apply(*b, e, c); }
        } else {
            Event buf[Batch];
            for (std::size_t i = 0; i < ev.size();) {
                std::size_t k = q->try_pop_n(buf, Batch);
                if (!k) { cpu_relax(); continue; }
                for (std::size_t j = 0; j < k; ++j) apply(*b, buf[j], c);
                i += k;
            }
        }
    });
    pin(0);
    for (const Event& e : ev) { h += risk_check(e, rounds); push(*q, e); }
    engine.join();
    double secs = std::chrono::duration<double>(Clock::now() - t0).count();
    st = snapshot(*b, c);
    chk = h;
    return double(ev.size()) / secs / 1e6;
}

// ---- false sharing in isolation: two threads, each bumping its own counter.
template <std::size_t Align>
struct TwoCounters {
    alignas(Align) std::atomic<std::uint64_t> a{0};
    alignas(Align) std::atomic<std::uint64_t> b{0};
};

template <class C>
double counters_ns_per_inc(std::size_t n) {
    auto c = std::make_unique<C>();
    auto bump = [n](std::atomic<std::uint64_t>& x) {  // per-thread stats counter
        for (std::size_t i = 0; i < n; ++i) x.fetch_add(1, std::memory_order_relaxed);
    };
    auto t0 = Clock::now();
    std::thread other([&] { pin(1); bump(c->b); });
    pin(0);
    bump(c->a);
    other.join();
    double ns = std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
    if (c->a.load() != n || c->b.load() != n) std::printf("  !! lost increments\n");
    return ns / double(n);
}

void print_rtt(const char* name, const std::vector<std::uint32_t>& r) {
    std::printf("    %-22s: p50 %5.0f  p99 %6.0f  p99.9 %6.0f ns\n", name, pct(r, 50), pct(r, 99),
                pct(r, 99.9));
}

}  // namespace

int main(int argc, char** argv) {
    std::size_t n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 2000000;
    std::uint64_t seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1;
    if (argc > 3) g_cpu[0] = std::atoi(argv[3]);
    if (argc > 4) g_cpu[1] = std::atoi(argv[4]);
    const int gw_rounds = argc > 5 ? std::atoi(argv[5]) : 32;

    constexpr std::size_t kCap = 1024;
    using Padded   = SpscQueue<std::uint64_t, kCap, true>;
    using Unpadded = SpscQueue<std::uint64_t, kCap, false>;
    using Locked   = MutexQueue<std::uint64_t, kCap>;

    std::printf("oms_bench_mt\n");
    std::printf("  hardware      : %s, %u hardware threads\n", cpu_model().c_str(),
                std::thread::hardware_concurrency());
    std::printf("  compiler      : %s\n", __VERSION__);
    std::printf("  pinning       : producer cpu %d, consumer cpu %d (-1 = OS picks)\n", g_cpu[0],
                g_cpu[1]);
    std::printf("  queue         : capacity %zu, SPSC acquire/release, no CAS\n", kCap);

    const std::size_t iters = 200000;
    std::printf("  round trip (ping-pong, %zu iters, includes 2 now() calls):\n", iters);
    print_rtt("spsc padded", ping_pong<Padded>(iters));
    print_rtt("spsc unpadded (shared)", ping_pong<Unpadded>(iters));
    print_rtt("mutex + deque", ping_pong<Locked>(iters));

    const std::size_t qn = 20000000;
    std::printf("  queue-only throughput (%zu x 8 B msgs):\n", qn);
    std::printf("    %-22s: %6.1f M msgs/s\n", "spsc padded", queue_throughput<Padded>(qn));
    std::printf("    %-22s: %6.1f M msgs/s\n", "spsc unpadded (shared)", queue_throughput<Unpadded>(qn));
    std::printf("    %-22s: %6.1f M msgs/s\n", "mutex + deque", queue_throughput<Locked>(qn));

    const std::size_t cn = 50000000;
    std::printf("  false sharing (2 threads, %zu increments each, own counter):\n", cn);
    std::printf("    %-22s: %6.2f ns/increment\n", "same cache line", counters_ns_per_inc<TwoCounters<8>>(cn));
    std::printf("    %-22s: %6.2f ns/increment\n", "separate lines", counters_ns_per_inc<TwoCounters<kCacheLine>>(cn));

    OrderId issued = 0;
    std::vector<Event> ev = make_stream(n, seed, issued);
    BookState tmp;
    std::uint64_t tmp_h;
    const double t_book = single_thread(ev, 0, tmp, tmp_h);  // book-only rate, for the work estimate
    bool all_same = true;
    for (int rounds : {0, gw_rounds}) {
        BookState ref, s1, s2, s3, s4;
        std::uint64_t h0, h1, h2, h3, h4;
        double t_single = single_thread(ev, rounds, ref, h0);
        double t_pad = pipeline<SpscQueue<Event, kCap, true>>(ev, rounds, s1, h1);
        double t_unpad = pipeline<SpscQueue<Event, kCap, false>>(ev, rounds, s2, h2);
        double t_mutex = pipeline<MutexQueue<Event, kCap>>(ev, rounds, s3, h3);
        double t_batch = pipeline<SpscQueue<Event, kCap, true>, 32>(ev, rounds, s4, h4);
        bool ok1 = s1 == ref && h1 == h0, ok2 = s2 == ref && h2 == h0, ok3 = s3 == ref && h3 == h0,
             ok4 = s4 == ref && h4 == h0;
        all_same &= ok1 && ok2 && ok3 && ok4;
        std::printf("  pipeline gateway -> queue -> book (%zu ops, seed %llu, gateway work %d rounds ~ %.0f ns/order):\n",
                    n, (unsigned long long)seed, rounds, std::max(0.0, 1e3 / t_single - 1e3 / t_book));
        std::printf("    %-22s: %6.2f M orders/s\n", "single thread", t_single);
        std::printf("    %-22s: %6.2f M orders/s  same book: %s\n", "spsc padded", t_pad, ok1 ? "yes" : "NO");
        std::printf("    %-22s: %6.2f M orders/s  same book: %s\n", "spsc unpadded (shared)", t_unpad, ok2 ? "yes" : "NO");
        std::printf("    %-22s: %6.2f M orders/s  same book: %s\n", "mutex + deque", t_mutex, ok3 ? "yes" : "NO");
        std::printf("    %-22s: %6.2f M orders/s  same book: %s\n", "spsc padded, pop x32", t_batch, ok4 ? "yes" : "NO");
    }
    return all_same ? 0 : 1;
}
