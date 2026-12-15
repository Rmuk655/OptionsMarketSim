// TCP gateway benchmark: epoll vs io_uring backends over loopback.
//
//   ./oms_bench_net backend=epoll|uring conns=8 orders=1000000 depth=16
//                   io_cpu=2 book_cpu=4 client_cpu=6,8 client_threads=1
//                   mode=block|spin multishot=1 seed=1
//
// Prints orders/s, client-side ack round trip percentiles and the I/O
// thread's syscalls per order. Exits non-zero if any order is lost, reordered
// or corrupted, or if the book differs from a single-thread replay.
#include <sys/utsname.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "net_client.hpp"

using namespace oms;
using namespace oms::bench;

int main(int argc, char** argv) {
    std::string backend = "epoll", mode = "block", client_cpu;
    std::size_t conns = 8, orders = 1000000;
    std::uint32_t depth = 16;
    int io_cpu = -1, book_cpu = -1, client_threads = 1;
    bool multishot = true;
    std::uint64_t seed = 1;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        const auto eq = a.find('=');
        if (eq == std::string::npos) { std::fprintf(stderr, "bad arg %s (want key=value)\n", argv[i]); return 2; }
        const std::string k = a.substr(0, eq), v = a.substr(eq + 1);
        if (k == "backend") backend = v;
        else if (k == "mode") mode = v;
        else if (k == "conns") conns = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "orders") orders = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "depth") depth = std::uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "io_cpu") io_cpu = std::atoi(v.c_str());
        else if (k == "book_cpu") book_cpu = std::atoi(v.c_str());
        else if (k == "client_cpu") client_cpu = v;
        else if (k == "client_threads") client_threads = std::atoi(v.c_str());
        else if (k == "multishot") multishot = v != "0";
        else if (k == "seed") seed = std::strtoull(v.c_str(), nullptr, 10);
        else { std::fprintf(stderr, "unknown arg %s\n", k.c_str()); return 2; }
    }
    if (conns == 0 || conns > 65535 || depth == 0 || client_threads < 1 ||
        (backend != "epoll" && backend != "uring") || (mode != "block" && mode != "spin")) {
        std::fprintf(stderr, "bad arguments\n");
        return 2;
    }
    if (backend == "uring" && !net::uring_available()) {
        std::fprintf(stderr, "io_uring backend not available (no liburing at build time, or kernel refused)\n");
        return 2;
    }
    std::vector<int> cpus;
    for (std::size_t p = 0; !client_cpu.empty() && p != std::string::npos;) {
        const std::size_t q = client_cpu.find(',', p);
        cpus.push_back(std::atoi(client_cpu.substr(p, q == std::string::npos ? q : q - p).c_str()));
        p = q == std::string::npos ? q : q + 1;
    }

    const std::size_t per_conn = orders / conns;
    const auto streams = make_wire_streams(conns, per_conn, seed);
    const std::size_t total = per_conn * conns;

    net::GatewayOptions opt;
    opt.backend = backend == "uring" ? net::Backend::Uring : net::Backend::Epoll;
    opt.expected_conns = int(conns);
    opt.book.max_live = 1u << 21;
    opt.book.max_ids = 1u << 23;
    opt.io_cpu = io_cpu;
    opt.book_cpu = book_cpu;
    opt.spin = mode == "spin";
    opt.multishot = multishot;
    opt.journal_reserve = total;
    if (total > opt.book.max_ids) { std::fprintf(stderr, "orders > %u\n", opt.book.max_ids); return 2; }

    net::Gateway g(opt);
    g.start();
    ClientResult r = run_clients(g.port(), streams, depth, client_threads, cpus, opt.spin);
    g.join();

    utsname u{};
    uname(&u);
    const net::IoStats& s = g.stats();
    std::printf("oms_bench_net\n");
    std::printf("  cpu           : %s\n", cpu_model().c_str());
    std::printf("  kernel        : %s\n", u.release);
    std::printf("  backend       : %s%s, mode %s\n", backend.c_str(),
                backend == "uring" ? (s.multishot ? " (multishot accept+recv, buffer ring)" : " (plain recv SQEs)") : "",
                mode.c_str());
    std::printf("  load          : %zu conns, %zu orders, depth %u per conn, %d client thread(s)\n",
                conns, total, depth, client_threads);
    std::printf("  pinning       : io cpu %d, book cpu %d, client cpu %s (-1/empty = OS pick)\n",
                io_cpu, book_cpu, client_cpu.empty() ? "-" : client_cpu.c_str());
    if (!g.error().empty()) { std::printf("  !! gateway error: %s\n", g.error().c_str()); return 1; }

    std::sort(r.rtt.begin(), r.rtt.end());
    const double n = double(total);
    std::printf("  throughput    : %.3f M orders/s (%.3f s)\n", n / r.secs / 1e6, r.secs);
    if (!r.rtt.empty())
        std::printf("  ack RTT (us)  : p50 %.1f  p99 %.1f  p99.9 %.1f  max %.1f\n", pct(r.rtt, 50) / 1e3,
                    pct(r.rtt, 99) / 1e3, pct(r.rtt, 99.9) / 1e3, double(r.rtt.back()) / 1e3);
    if (opt.backend == net::Backend::Epoll)
        std::printf("  syscalls      : %.3f per order (epoll_wait %.3f, recv %.3f, send %.3f)\n",
                    double(s.syscalls()) / n, double(s.epoll_wait) / n, double(s.recv) / n, double(s.send) / n);
    else
        std::printf("  syscalls      : %.3f per order (io_uring_enter %.3f; %.3f CQEs per order)\n",
                    double(s.syscalls()) / n, double(s.uring_enter) / n, double(s.cqes) / n);

    std::printf("  io thread cpu : user %.3f s, sys %.3f s (%.0f%% of wall busy)\n", s.user_s, s.sys_s,
                100.0 * (s.user_s + s.sys_s) / r.secs);

    const char* why = "";
    bool ok = r.in_order && r.acks == total && s.acks == total;
    if (!ok) why = "client saw a missing, extra or out-of-order ack";
    if (ok) ok = verify_gateway(g, streams, opt.book, &why);
    const net::BookState st = g.state();
    std::printf("  check         : %s (%llu acks, %llu fills, bid %d ask %d, %u resting)%s%s\n",
                ok ? "OK" : "MISMATCH", (unsigned long long)r.acks, (unsigned long long)st.fills, st.bid, st.ask,
                st.live, ok ? "" : ": ", ok ? "" : why);
    return ok ? 0 : 1;
}
