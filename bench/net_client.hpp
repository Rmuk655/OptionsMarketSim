// Load generator for the TCP gateway: each client thread drives its share of
// the connections with epoll, keeps up to `depth` orders in flight per
// connection (pipelining) and times every order from send() to its ack.
#pragma once
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

#include "oms/gateway.hpp"
#include "stream.hpp"

namespace oms::bench {

// One order stream per connection; tag = connection index, seq from 0.
inline std::vector<std::vector<net::WireOrder>> make_wire_streams(std::size_t conns, std::size_t per_conn,
                                                                   std::uint64_t seed) {
    std::vector<std::vector<net::WireOrder>> s(conns);
    for (std::size_t c = 0; c < conns; ++c) {
        OrderId issued = 0;
        std::uint32_t seq = 0;
        for (const Event& e : make_stream(per_conn, seed + c, issued)) {
            net::WireOrder w{};
            w.seq = seq++;
            w.op = std::uint8_t(e.op == Op::Limit ? net::WireOp::Limit
                                : e.op == Op::Cancel ? net::WireOp::Cancel : net::WireOp::Market);
            w.side = std::uint8_t(e.side);
            w.tag = std::uint16_t(c);
            w.price = e.price;
            w.qty = e.qty;
            w.cancel_id = e.id;
            s[c].push_back(w);
        }
    }
    return s;
}

inline std::size_t total_orders(const std::vector<std::vector<net::WireOrder>>& streams) {
    std::size_t n = 0;
    for (const auto& s : streams) n += s.size();
    return n;
}

struct ClientResult {
    std::uint64_t acks = 0;
    bool in_order = true;            // every ack carried the next expected seq
    std::vector<std::uint32_t> rtt;  // ns, send() of the order to receipt of its ack
    double secs = 0;
};

// Runs `threads` client threads over streams.size() connections and returns
// once every order is acknowledged (or a connection fails).
inline ClientResult run_clients(std::uint16_t port, const std::vector<std::vector<net::WireOrder>>& streams,
                                std::uint32_t depth, int threads, const std::vector<int>& cpus, bool spin) {
    using Clock = std::chrono::steady_clock;
    struct C {
        int fd = -1;
        const net::WireOrder* msgs = nullptr;
        std::size_t n = 0, sent_bytes = 0, acked = 0;
        std::vector<Clock::time_point> ts;
        char carry[sizeof(net::WireAck)];
        std::size_t carry_len = 0;
        bool want_out = false;
    };
    const std::size_t nconn = streams.size();
    std::vector<C> cs(nconn);
    for (std::size_t i = 0; i < nconn; ++i) {
        C& c = cs[i];
        c.msgs = streams[i].data();
        c.n = streams[i].size();
        c.ts.resize(c.n);
        c.fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons(port);
        if (::connect(c.fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) < 0) return {0, false, {}, 0};
        int one = 1;
        ::setsockopt(c.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        ::fcntl(c.fd, F_SETFL, O_NONBLOCK);
    }
    std::vector<std::vector<std::uint32_t>> rtts(static_cast<std::size_t>(threads));
    for (auto& v : rtts) v.reserve(total_orders(streams) / std::size_t(threads) + 1);
    std::atomic<bool> bad{false};
    const auto t0 = Clock::now();
    auto worker = [&](int t) {
        if (!cpus.empty()) net::pin_this_thread(cpus[std::size_t(t) % cpus.size()]);
        int ep = ::epoll_create1(EPOLL_CLOEXEC);
        std::vector<std::size_t> mine;
        for (std::size_t i = std::size_t(t); i < nconn; i += std::size_t(threads)) mine.push_back(i);
        auto arm = [&](std::size_t i, int op) {
            epoll_event ev{};
            ev.events = EPOLLIN | (cs[i].want_out ? EPOLLOUT : 0u);
            ev.data.u64 = i;
            ::epoll_ctl(ep, op, cs[i].fd, &ev);
        };
        for (std::size_t i : mine) arm(i, EPOLL_CTL_ADD);
        auto& rtt = rtts[std::size_t(t)];
        // Send everything the in-flight window allows, in one send() when possible.
        auto pump = [&](std::size_t i) {
            C& c = cs[i];
            constexpr std::size_t k = sizeof(net::WireOrder);
            const std::size_t limit = std::min(c.n, c.acked + depth) * k;
            bool out = false;
            while (c.sent_bytes < limit) {
                ssize_t r = ::send(c.fd, reinterpret_cast<const char*>(c.msgs) + c.sent_bytes,
                                   limit - c.sent_bytes, MSG_NOSIGNAL);
                if (r <= 0) {
                    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) out = true;
                    else bad = true;
                    break;
                }
                const auto now = Clock::now();
                const std::size_t from = (c.sent_bytes + k - 1) / k;  // first order not yet fully sent
                c.sent_bytes += std::size_t(r);
                for (std::size_t m = from; m < c.sent_bytes / k; ++m) c.ts[m] = now;
            }
            if (out != c.want_out) { c.want_out = out; arm(i, EPOLL_CTL_MOD); }
        };
        std::size_t left = 0;
        for (std::size_t i : mine) { left += cs[i].n; pump(i); }
        std::vector<char> buf(64 * 1024);
        epoll_event evs[64];
        while (left && !bad) {
            int n = ::epoll_wait(ep, evs, 64, spin ? 0 : 1000);
            for (int e = 0; e < n; ++e) {
                const std::size_t i = evs[e].data.u64;
                C& c = cs[i];
                if (evs[e].events & EPOLLOUT) pump(i);
                if (!(evs[e].events & (EPOLLIN | EPOLLHUP | EPOLLERR))) continue;
                ssize_t r = ::recv(c.fd, buf.data(), buf.size(), 0);
                if (r <= 0) {
                    if (r == 0 || (errno != EAGAIN && errno != EINTR)) bad = true;
                    continue;
                }
                const auto now = Clock::now();
                const char* p = buf.data();
                std::size_t len = std::size_t(r);
                constexpr std::size_t k = sizeof(net::WireAck);
                auto on_ack = [&](const char* q) {
                    net::WireAck a;
                    std::memcpy(&a, q, k);
                    if (c.acked >= c.n || a.seq != c.acked) { bad = true; return; }
                    rtt.push_back(std::uint32_t(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(now - c.ts[c.acked]).count()));
                    ++c.acked;
                    --left;
                };
                if (c.carry_len) {
                    std::size_t take = std::min(k - c.carry_len, len);
                    std::memcpy(c.carry + c.carry_len, p, take);
                    c.carry_len += take; p += take; len -= take;
                    if (c.carry_len == k) { on_ack(c.carry); c.carry_len = 0; }
                }
                for (; len >= k; p += k, len -= k) on_ack(p);
                if (len) { std::memcpy(c.carry, p, len); c.carry_len = len; }
                pump(i);
            }
        }
        ::close(ep);
        for (std::size_t i : mine) { ::close(cs[i].fd); cs[i].fd = -1; }  // gateway sees EOF
    };
    std::vector<std::thread> ths;
    for (int t = 1; t < threads; ++t) ths.emplace_back(worker, t);
    worker(0);
    for (auto& th : ths) th.join();
    ClientResult res;
    res.secs = std::chrono::duration<double>(Clock::now() - t0).count();
    res.in_order = !bad;
    for (auto& v : rtts) { res.acks += v.size(); res.rtt.insert(res.rtt.end(), v.begin(), v.end()); }
    return res;
}

// Checks the gateway's journal against the streams that were sent: every order
// arrived once, unchanged, in per-connection order; then compares the live
// book with a single-thread replay of the journal.
inline bool verify_gateway(const net::Gateway& g, const std::vector<std::vector<net::WireOrder>>& streams,
                           const Config& cfg, const char** why) {
    const auto& j = g.journal();
    std::vector<std::size_t> next(streams.size(), 0);
    if (j.size() != total_orders(streams)) { *why = "journal size != orders sent"; return false; }
    for (const net::InMsg& m : j) {
        const std::size_t t = m.order.tag;
        if (t >= streams.size() || next[t] >= streams[t].size() ||
            std::memcmp(&streams[t][next[t]], &m.order, sizeof(net::WireOrder)) != 0) {
            *why = "order lost, duplicated, reordered or corrupted";
            return false;
        }
        ++next[t];
    }
    if (!(net::replay(j.begin(), j.end(), cfg) == g.state())) {
        *why = "book state != single-thread replay";
        return false;
    }
    return true;
}

}  // namespace oms::bench
