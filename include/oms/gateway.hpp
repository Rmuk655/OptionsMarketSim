// TCP order gateway in front of one OrderBook (Linux only).
//
//   clients --TCP--> I/O thread --SpscQueue--> book thread
//   clients <--acks-- I/O thread <--SpscQueue-- book thread
//
// The I/O thread owns every socket; the book thread owns the book and never
// touches a socket. Two interchangeable I/O backends run the same loop shape:
//   - Epoll: level-triggered epoll over nonblocking sockets, recv/send syscalls.
//   - Uring: io_uring (liburing, built when OMS_HAVE_URING is defined):
//     multishot accept, multishot recv into a provided buffer ring (plain recv
//     SQEs as a fallback), one send SQE in flight per connection, and every
//     SQE prepared in a loop iteration submitted with one io_uring_enter.
// Wire format: fixed-size little-endian structs (loopback only, no versioning).
// Every order gets one WireAck, in order, on the connection it came from.
#pragma once
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sched.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef OMS_HAVE_URING
#include <liburing.h>
#endif

#include "oms/order_book.hpp"
#include "oms/spsc_queue.hpp"

namespace oms::net {

enum class WireOp : std::uint8_t { Limit, Cancel, Market };

struct WireOrder {               // client -> gateway, 20 bytes
    std::uint32_t seq;           // per-connection sequence number, from 0
    std::uint8_t  op;            // WireOp
    std::uint8_t  side;          // Side
    std::uint16_t tag;           // client's connection index (echoed nowhere; for checks)
    Price         price;
    Qty           qty;
    OrderId       cancel_id;
};
struct WireAck {                 // gateway -> client, 16 bytes
    std::uint32_t seq;           // seq of the order this acknowledges
    std::uint8_t  status;        // Status; cancels: Ok
    std::uint8_t  pad[3];
    OrderId       order_id;      // 0 for cancels and rejects
    Qty           filled;        // cancels: 1 if a live order was removed
};
static_assert(sizeof(WireOrder) == 20 && sizeof(WireAck) == 16, "wire layout");

struct BookState {
    std::uint64_t fills = 0, applied = 0;
    Price bid = 0, ask = 0;
    std::uint32_t live = 0;
    bool operator==(const BookState& o) const {
        return fills == o.fills && applied == o.applied && bid == o.bid && ask == o.ask &&
               live == o.live;
    }
};

// Applies one wire order; malformed fields are rejected, not trusted.
inline WireAck apply(OrderBook& b, const WireOrder& o, std::uint64_t& fills) {
    auto sink = [&fills](const Fill&) { ++fills; };
    WireAck a{o.seq, std::uint8_t(Status::Ok), {0, 0, 0}, 0, 0};
    const bool side_ok = o.side <= std::uint8_t(Side::Sell);
    Result r{0, 0, 0, Status::Rejected};
    switch (WireOp(o.op)) {
        case WireOp::Limit:
            if (side_ok) r = b.limit(Side(o.side), o.price, o.qty, 0, sink);
            break;
        case WireOp::Market:
            if (side_ok) r = b.market(Side(o.side), o.qty, 0, sink);
            break;
        case WireOp::Cancel:
            a.filled = b.cancel(o.cancel_id) ? 1 : 0;
            return a;
        default: break;
    }
    a.status = std::uint8_t(r.status);
    a.order_id = r.id;
    a.filled = r.filled;
    return a;
}

inline BookState snapshot(const OrderBook& b, std::uint64_t fills, std::uint64_t applied) {
    return {fills, applied, b.best_bid(), b.best_ask(), b.live_orders()};
}

// Single-thread replay of a journal, for checking the threaded gateway.
template <class It>
BookState replay(It first, It last, const Config& cfg) {
    auto b = std::make_unique<OrderBook>(cfg);
    std::uint64_t fills = 0, n = 0;
    for (; first != last; ++first, ++n) apply(*b, first->order, fills);
    return snapshot(*b, fills, n);
}

inline void pin_this_thread(int cpu) {
    if (cpu < 0) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
}

inline void cpu_relax() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}

enum class Backend { Epoll, Uring };

inline bool uring_available() {
#ifdef OMS_HAVE_URING
    io_uring ring;
    if (io_uring_queue_init(2, &ring, 0) < 0) return false;
    io_uring_queue_exit(&ring);
    return true;
#else
    return false;
#endif
}

struct GatewayOptions {
    Backend backend = Backend::Epoll;
    int     expected_conns = 1;  // the gateway exits once this many have connected and closed
    Config  book;
    int     io_cpu = -1, book_cpu = -1;
    bool    spin = false;        // never block in epoll_wait / io_uring_enter
    bool    multishot = true;    // io_uring: multishot recv + buffer ring (else plain recv)
    std::size_t journal_reserve = 0;
};

// Syscalls issued by the I/O thread (counted at the call sites).
struct IoStats {
    std::uint64_t orders = 0, acks = 0, accepts = 0;
    std::uint64_t epoll_wait = 0, recv = 0, send = 0;  // epoll backend
    std::uint64_t uring_enter = 0, cqes = 0;           // io_uring backend
    bool multishot = false;
    double user_s = 0, sys_s = 0;                      // I/O thread CPU time
    std::uint64_t syscalls() const { return epoll_wait + recv + send + uring_enter; }
};

struct InMsg  { std::uint32_t conn; WireOrder order; };
struct OutMsg { std::uint32_t conn; WireAck ack; };

class Gateway {
public:
    explicit Gateway(const GatewayOptions& opt) : opt_(opt) {
#ifndef OMS_HAVE_URING
        if (opt.backend == Backend::Uring) throw std::runtime_error("built without liburing");
#endif
        lfd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (lfd_ < 0) throw std::runtime_error("socket");
        int one = 1;
        ::setsockopt(lfd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;  // kernel picks a free port
        socklen_t len = sizeof(a);
        if (::bind(lfd_, reinterpret_cast<sockaddr*>(&a), sizeof(a)) < 0 ||
            ::listen(lfd_, 1024) < 0 ||
            ::getsockname(lfd_, reinterpret_cast<sockaddr*>(&a), &len) < 0) {
            ::close(lfd_);
            throw std::runtime_error("bind/listen");
        }
        port_ = ntohs(a.sin_port);
        book_ = std::make_unique<OrderBook>(opt.book);
        journal_.reserve(opt.journal_reserve);
    }
    ~Gateway() {
        join();
        ::close(lfd_);
    }
    Gateway(const Gateway&) = delete;
    Gateway& operator=(const Gateway&) = delete;

    std::uint16_t port() const { return port_; }

    void start() {
        book_thr_ = std::thread([this] { book_loop(); });
        io_thr_ = std::thread([this] {
            pin_this_thread(opt_.io_cpu);
            try {
#ifdef OMS_HAVE_URING
                if (opt_.backend == Backend::Uring) run_uring(); else
#endif
                run_epoll();
            } catch (const std::exception& e) {
                error_ = e.what();
            }
            rusage ru{};
            getrusage(RUSAGE_THREAD, &ru);
            st_.user_s = double(ru.ru_utime.tv_sec) + double(ru.ru_utime.tv_usec) / 1e6;
            st_.sys_s = double(ru.ru_stime.tv_sec) + double(ru.ru_stime.tv_usec) / 1e6;
            stop_.store(true, std::memory_order_release);
        });
    }
    // Returns once every expected connection has closed and every ack is out.
    void join() {
        if (io_thr_.joinable()) io_thr_.join();
        if (book_thr_.joinable()) book_thr_.join();
    }

    // Valid after join().
    const IoStats& stats() const { return st_; }
    const std::string& error() const { return error_; }
    BookState state() const { return snapshot(*book_, fills_, journal_.size()); }
    const std::vector<InMsg>& journal() const { return journal_; }  // apply order

private:
    struct Conn {
        int fd = -1;
        bool open = true, eof = false, want_out = false, dirty = false;
        std::uint32_t carry_len = 0;
        char carry[sizeof(WireOrder)];
        std::vector<char> out;       // acks not yet handed to the kernel
        std::vector<char> inflight;  // io_uring: buffer of the send SQE in flight
        std::size_t inflight_off = 0;
        bool sending = false;
        std::vector<char> rbuf;      // io_uring plain-recv fallback buffer
    };

    // ---- book thread
    void book_loop() {
        pin_this_thread(opt_.book_cpu);
        InMsg batch[64];
        for (;;) {
            std::size_t n = in_->try_pop_n(batch, 64);
            if (n == 0) {
                if (stop_.load(std::memory_order_acquire) && in_->size() == 0) break;
                cpu_relax();
                continue;
            }
            for (std::size_t i = 0; i < n; ++i) {
                OutMsg m{batch[i].conn, apply(*book_, batch[i].order, fills_)};
                journal_.push_back(batch[i]);
                // stop_ while full only if the I/O thread died: drop instead of hanging join()
                while (!out_->try_push(m) && !stop_.load(std::memory_order_acquire)) cpu_relax();
            }
        }
    }

    // ---- shared I/O-thread helpers
    bool finished() const {
        return accepted_ == std::size_t(opt_.expected_conns) && open_ == 0 && pushed_ == acked_;
    }

    // Moves ready acks into per-connection output buffers.
    std::size_t drain_acks() {
        OutMsg m[256];
        std::size_t total = 0, n;
        while ((n = out_->try_pop_n(m, 256)) > 0) {
            for (std::size_t i = 0; i < n; ++i) {
                Conn& c = conns_[m[i].conn];
                const char* p = reinterpret_cast<const char*>(&m[i].ack);
                c.out.insert(c.out.end(), p, p + sizeof(WireAck));
                if (!c.dirty) { c.dirty = true; dirty_.push_back(m[i].conn); }
            }
            total += n;
        }
        acked_ += total;
        st_.acks += total;
        return total;
    }

    void push_order(std::uint32_t conn, const char* p) {
        InMsg m;
        m.conn = conn;
        std::memcpy(&m.order, p, sizeof(WireOrder));
        while (!in_->try_push(m)) { drain_acks(); cpu_relax(); }  // never deadlock on a full ack queue
        ++pushed_;
        ++st_.orders;
    }

    // Splits a byte run into whole orders; a partial order is carried over.
    void on_bytes(std::uint32_t ci, const char* p, std::size_t n) {
        Conn& c = conns_[ci];
        constexpr std::size_t k = sizeof(WireOrder);
        if (c.carry_len) {
            std::size_t take = std::min<std::size_t>(k - c.carry_len, n);
            std::memcpy(c.carry + c.carry_len, p, take);
            c.carry_len += std::uint32_t(take);
            p += take;
            n -= take;
            if (c.carry_len < k) return;
            push_order(ci, c.carry);
            c.carry_len = 0;
        }
        for (; n >= k; p += k, n -= k) push_order(ci, p);
        if (n) { std::memcpy(c.carry, p, n); c.carry_len = std::uint32_t(n); }
    }

    std::uint32_t add_conn(int fd) {
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        conns_.emplace_back();
        conns_.back().fd = fd;
        ++accepted_;
        ++open_;
        ++st_.accepts;
        return std::uint32_t(conns_.size() - 1);
    }

    // ---- epoll backend
    static constexpr std::uint64_t kListenTag = ~std::uint64_t(0);

    void ep_set(int ep, std::uint32_t ci, bool want_out) {
        epoll_event ev{};
        ev.events = EPOLLIN | (want_out ? EPOLLOUT : 0u);
        ev.data.u64 = ci;
        ::epoll_ctl(ep, EPOLL_CTL_MOD, conns_[ci].fd, &ev);
        conns_[ci].want_out = want_out;
    }

    void ep_flush(int ep, std::uint32_t ci) {
        Conn& c = conns_[ci];
        std::size_t off = 0;
        while (c.open && off < c.out.size()) {
            ssize_t n = ::send(c.fd, c.out.data() + off, c.out.size() - off, MSG_NOSIGNAL);
            ++st_.send;
            if (n > 0) { off += std::size_t(n); continue; }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (!c.want_out) ep_set(ep, ci, true);  // kernel buffer full: wait for EPOLLOUT
                break;
            }
            off = c.out.size();  // peer gone: drop
        }
        c.out.erase(c.out.begin(), c.out.begin() + std::ptrdiff_t(std::min(off, c.out.size())));
        if (c.out.empty() && c.want_out && c.open) ep_set(ep, ci, false);
    }

    void ep_close(int ep, std::uint32_t ci) {
        Conn& c = conns_[ci];
        ::epoll_ctl(ep, EPOLL_CTL_DEL, c.fd, nullptr);
        ::close(c.fd);
        c.open = false;
        c.out.clear();
        --open_;
    }

    void run_epoll() {
        int ep = ::epoll_create1(EPOLL_CLOEXEC);
        if (ep < 0) throw std::runtime_error("epoll_create1");
        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.u64 = kListenTag;
        ::epoll_ctl(ep, EPOLL_CTL_ADD, lfd_, &ev);
        std::vector<char> rbuf(64 * 1024);
        epoll_event evs[64];
        while (!finished()) {
            drain_acks();
            for (std::uint32_t ci : dirty_) { conns_[ci].dirty = false; ep_flush(ep, ci); }
            dirty_.clear();
            const int timeout = (opt_.spin || pushed_ != acked_) ? 0 : -1;
            int n = ::epoll_wait(ep, evs, 64, timeout);
            ++st_.epoll_wait;
            for (int i = 0; i < n; ++i) {
                if (evs[i].data.u64 == kListenTag) {
                    int fd;
                    while ((fd = ::accept4(lfd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC)) >= 0) {
                        std::uint32_t ci = add_conn(fd);
                        epoll_event cev{};
                        cev.events = EPOLLIN;
                        cev.data.u64 = ci;
                        ::epoll_ctl(ep, EPOLL_CTL_ADD, fd, &cev);
                    }
                    continue;
                }
                const auto ci = std::uint32_t(evs[i].data.u64);
                if (!conns_[ci].open) continue;
                if (evs[i].events & EPOLLOUT) ep_flush(ep, ci);
                if (evs[i].events & (EPOLLIN | EPOLLHUP | EPOLLERR)) {
                    // Level-triggered: one recv per wakeup; leftover data fires again.
                    ssize_t r = ::recv(conns_[ci].fd, rbuf.data(), rbuf.size(), 0);
                    ++st_.recv;
                    if (r > 0) on_bytes(ci, rbuf.data(), std::size_t(r));
                    else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                        ep_close(ep, ci);
                }
            }
        }
        ::close(ep);
    }

#ifdef OMS_HAVE_URING
    // ---- io_uring backend
    enum Kind : std::uint64_t { kAccept = 1, kRecv = 2, kSend = 3 };
    static constexpr unsigned kBufs = 512, kBufSize = 4096;
    static constexpr int kBgid = 7;

    static std::uint64_t tag(Kind k, std::uint32_t ci) { return (std::uint64_t(k) << 32) | ci; }

    io_uring_sqe* sqe(io_uring& ring) {
        io_uring_sqe* s = io_uring_get_sqe(&ring);
        if (!s) {  // SQ full: flush it first
            io_uring_submit(&ring);
            ++st_.uring_enter;
            s = io_uring_get_sqe(&ring);
        }
        return s;
    }

    void ur_recv(io_uring& ring, std::uint32_t ci) {
        Conn& c = conns_[ci];
        io_uring_sqe* s = sqe(ring);
        if (st_.multishot) {
            io_uring_prep_recv_multishot(s, c.fd, nullptr, 0, 0);
            s->flags |= IOSQE_BUFFER_SELECT;
            s->buf_group = kBgid;
        } else {
            io_uring_prep_recv(s, c.fd, c.rbuf.data(), c.rbuf.size(), 0);
        }
        io_uring_sqe_set_data64(s, tag(kRecv, ci));
    }

    void ur_send(io_uring& ring, std::uint32_t ci) {
        Conn& c = conns_[ci];
        if (c.sending || c.out.empty() || !c.open) return;
        c.inflight.swap(c.out);
        c.out.clear();
        c.inflight_off = 0;
        c.sending = true;
        io_uring_sqe* s = sqe(ring);
        io_uring_prep_send(s, c.fd, c.inflight.data(), c.inflight.size(), MSG_NOSIGNAL);
        io_uring_sqe_set_data64(s, tag(kSend, ci));
    }

    void ur_maybe_close(std::uint32_t ci) {
        Conn& c = conns_[ci];
        if (c.open && c.eof && !c.sending) {
            ::close(c.fd);
            c.open = false;
            --open_;
        }
    }

    void ur_accept(io_uring& ring) {
        io_uring_sqe* s = sqe(ring);
        io_uring_prep_multishot_accept(s, lfd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        io_uring_sqe_set_data64(s, tag(kAccept, 0));
    }

    void ur_cqe(io_uring& ring, const io_uring_cqe* cqe, char* bufs, io_uring_buf_ring* br) {
        const std::uint64_t ud = io_uring_cqe_get_data64(cqe);
        const auto ci = std::uint32_t(ud);
        const int res = cqe->res;
        const bool more = cqe->flags & IORING_CQE_F_MORE;
        switch (Kind(ud >> 32)) {
            case kAccept:
                if (res >= 0) {
                    std::uint32_t nc = add_conn(res);
                    if (!st_.multishot) conns_[nc].rbuf.resize(64 * 1024);
                    ur_recv(ring, nc);
                }
                if (!more) ur_accept(ring);  // multishot ended (or error): re-arm
                break;
            case kRecv: {
                if (res > 0) {
                    if (st_.multishot) {
                        const unsigned bid = cqe->flags >> IORING_CQE_BUFFER_SHIFT;
                        char* p = bufs + std::size_t(bid) * kBufSize;
                        on_bytes(ci, p, std::size_t(res));
                        io_uring_buf_ring_add(br, p, kBufSize, std::uint16_t(bid),
                                              io_uring_buf_ring_mask(kBufs), 0);
                        io_uring_buf_ring_advance(br, 1);
                    } else {
                        on_bytes(ci, conns_[ci].rbuf.data(), std::size_t(res));
                    }
                }
                const bool rearm = res > 0 || res == -ENOBUFS || res == -EINTR || res == -EAGAIN;
                if (!st_.multishot || !more) {
                    if (rearm) ur_recv(ring, ci);
                    else { conns_[ci].eof = true; ur_maybe_close(ci); }
                }
                break;
            }
            case kSend: {
                Conn& c = conns_[ci];
                if (res > 0 && c.inflight_off + std::size_t(res) < c.inflight.size()) {
                    c.inflight_off += std::size_t(res);  // short send: send the rest
                    io_uring_sqe* s = sqe(ring);
                    io_uring_prep_send(s, c.fd, c.inflight.data() + c.inflight_off,
                                       c.inflight.size() - c.inflight_off, MSG_NOSIGNAL);
                    io_uring_sqe_set_data64(s, tag(kSend, ci));
                    break;
                }
                c.sending = false;
                c.inflight.clear();
                ur_send(ring, ci);  // acks that queued up meanwhile
                ur_maybe_close(ci);
                break;
            }
        }
    }

    void run_uring() {
        io_uring ring;
        int ret = io_uring_queue_init(4096, &ring, 0);
        if (ret < 0) throw std::runtime_error(std::string("io_uring_queue_init: ") + std::strerror(-ret));
        std::unique_ptr<char[]> bufs;
        io_uring_buf_ring* br = nullptr;
        if (opt_.multishot) {
            br = io_uring_setup_buf_ring(&ring, kBufs, kBgid, 0, &ret);
            if (br) {
                bufs.reset(new char[std::size_t(kBufs) * kBufSize]);
                for (unsigned i = 0; i < kBufs; ++i)
                    io_uring_buf_ring_add(br, bufs.get() + std::size_t(i) * kBufSize, kBufSize,
                                          std::uint16_t(i), io_uring_buf_ring_mask(kBufs), int(i));
                io_uring_buf_ring_advance(br, int(kBufs));
            }
        }
        st_.multishot = br != nullptr;  // kernel without buffer rings: plain recv SQEs
        ur_accept(ring);
        while (!finished()) {
            drain_acks();
            for (std::uint32_t ci : dirty_) { conns_[ci].dirty = false; ur_send(ring, ci); }
            dirty_.clear();
            if (opt_.spin || pushed_ != acked_) {
                if (io_uring_sq_ready(&ring)) { io_uring_submit(&ring); ++st_.uring_enter; }
            } else {
                io_uring_submit_and_wait(&ring, 1);  // one enter: submit and block
                ++st_.uring_enter;
            }
            unsigned head, seen = 0;
            io_uring_cqe* cqe;
            io_uring_for_each_cqe(&ring, head, cqe) {
                ur_cqe(ring, cqe, bufs.get(), br);
                ++seen;
            }
            io_uring_cq_advance(&ring, seen);
            st_.cqes += seen;
        }
        if (br) io_uring_free_buf_ring(&ring, br, kBufs, kBgid);
        io_uring_queue_exit(&ring);  // cancels the armed multishot accept
    }
#endif

    GatewayOptions opt_;
    int lfd_ = -1;
    std::uint16_t port_ = 0;
    std::unique_ptr<OrderBook> book_;
    std::unique_ptr<SpscQueue<InMsg, 1u << 16>> in_ = std::make_unique<SpscQueue<InMsg, 1u << 16>>();
    std::unique_ptr<SpscQueue<OutMsg, 1u << 16>> out_ = std::make_unique<SpscQueue<OutMsg, 1u << 16>>();
    std::atomic<bool> stop_{false};
    std::thread io_thr_, book_thr_;
    // book thread only
    std::uint64_t fills_ = 0;
    std::vector<InMsg> journal_;
    // I/O thread only
    std::vector<Conn> conns_;
    std::vector<std::uint32_t> dirty_;
    std::size_t accepted_ = 0, open_ = 0;
    std::uint64_t pushed_ = 0, acked_ = 0;
    IoStats st_;
    std::string error_;
};

}  // namespace oms::net
