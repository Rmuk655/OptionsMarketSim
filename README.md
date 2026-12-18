# Options Market Simulator

A C++17 limit order book for options contracts with Black-Scholes fair-value reference pricing, a lock-free SPSC pipeline between gateway and matching threads, and a TCP order gateway with epoll and io_uring backends. No dependencies beyond a C++17 compiler and CMake (liburing optional).

**Key results** (13th Gen Intel Core i7-13700H under WSL2, g++ 13.3.0 `-O2`; setup, method and full tables in [Benchmark](#benchmark), [Concurrency](#concurrency-lock-free-spsc-pipeline) and [Network gateway](#network-gateway-epoll-vs-io_uring)):

| Measurement | Result |
|---|---|
| Order book latency, all ops, p50 (2M-op stream, median of 5 runs) | 129 ns (was 163 ns) |
| Cancel p50, after profiling-led liveness-bitmap fix | 277 ns to 109 ns |
| SPSC queue core-to-core round trip, p50 | 185 to 265 ns (mutex + `std::deque`: 0.9 to 1.2 µs) |
| SPSC queue-only throughput, 8-byte messages | 62 to 84 M msgs/s (mutex queue: 5 to 9 M) |
| Gateway-plus-book pipeline vs one thread, when the gateway does per-order work | 1.3 to 1.8x faster |
| TCP gateway over loopback, 8 connections x 16 in flight | 2.8 M orders/s, every run replay-checked against a single-thread book |
| io_uring vs epoll | about 10x fewer syscalls per order at similar throughput (TCP stack work dominates) |
| Tests | 126 checks incl. golden fill-for-fill streams; clean under ASan + UBSan, SPSC and gateway under TSan |

```mermaid
flowchart LR
    CL[TCP clients<br/>20-byte binary orders] --> IO[I/O thread<br/>epoll or io_uring]
    IO -- SPSC queue --> BK[book thread<br/>oms::OrderBook]
    BK -- SPSC queue: acks --> IO
    IO --> CL
    CLI[CLI and seeded demo] --> MK[Market layer<br/>contracts, option chain]
    MK --> BK2[oms::OrderBook per contract]
    BK2 -- fills --> TL[trade log + Black-Scholes<br/>fair value and implied vol]
    TL --> AN[analytics: 4-panel SVG]
```

| Component | What it is |
|---|---|
| **Order book** (`order_book.hpp`) | Price-time priority matching: limit and market orders, partial fills, O(1) cancel by id, no heap allocation after construction |
| **Pricing** (`pricing.hpp/.cpp`) | Black-Scholes price, bisection implied-vol solver, finite-difference Greeks. Independent of the book |
| **Market** (`market.hpp/.cpp`) | Many contracts, symbols, spot updates, option chain; every trade is tagged with the Black-Scholes fair value and spot at execution |
| **Analytics** (`analytics.hpp/.cpp`) | Session statistics and a 4-panel SVG dashboard (price vs fair value, edge histogram, cumulative edge, implied vol per trade) |
| **Simulator** (`simulator.cpp`, `main.cpp`) | Interactive CLI and a seeded automated demo |

The edge (trade price − fair value) shows whether the market prices efficiently around the model; the implied vol of each trade shows what volatility the market implies versus the model's input. The demo submits random orders within ±$0.30 of fair value, so it exercises the analytics rather than testing market efficiency.

## Usage

```bash
cmake -S . -B build -G Ninja          # Release = -O2 -Wall -Wextra -Wpedantic
cmake --build build -j4
./build/oms_sim                       # interactive CLI
./build/oms_sim --demo                # seeded demo, writes market_analytics.svg
./build/oms_sim --underlying TSLA --spot 200 --sigma 0.35 --rate 0.05
```

```
add  <strike> <expiry_months> <call|put>   Add a new contract
buy  <symbol>  <price>  <qty>              Submit a buy  limit order
sell <symbol>  <price>  <qty>              Submit a sell limit order
cancel <order_id>                          Cancel an open order
book <symbol>                              Show order book depth
chain                                      Show full option chain
spot <price>                               Update underlying spot price
plot <symbol>                              Write market_analytics.svg for a contract
trades [symbol]                            List all trades
help | quit
```

```
>>> add 150 6 call
  Added AAPL150C6M  FV=$10.333
>>> buy  AAPL150C6M 10.25 5
>>> sell AAPL150C6M 10.20 3
  ✓ TRADE  3x AAPL150C6M @ $10.250  FV=$10.333  edge=-0.083  IV=...%
```

A trade executes at the resting order's price. Order ids are shared across all contracts. Prices must lie on the tick grid (0.001 by default); an off-grid price is rejected rather than rounded.

## Design

```
 orders/cancels -> ContractBook -> oms::OrderBook --Fill{buy_id, sell_id, price, qty}--> Trade log
                   (dollars<->ticks)  bids[price] / asks[price]   (callback, no allocation)    + Black-Scholes
                                      -> FIFO list of pool slots                               fair value, IV
                                      id -> slot (+ liveness bits)
```

| Decision | Choice | Tradeoff |
|---|---|---|
| Prices | Integer ticks (`int32`) in `[0, max_price]` | No float compares; the band is fixed per book (3 × max(spot, strike) by default) |
| Price levels | Flat arrays `bids[price]`, `asks[price]` of `{head, tail}` | O(1) level lookup, no per-level allocation, versus `std::map<price, std::list>`. Memory is proportional to the band |
| FIFO per level | Intrusive doubly-linked list over a pre-allocated node pool with 32-bit indices | Cancel unlinks in O(1); the free list recycles slots. The pool size (`max_live`) is a hard limit |
| Order lookup | `id -> slot` array plus a 1-bit-per-id liveness bitmap | O(1) cancel; dead ids never touch the large table. Memory grows with `max_ids` |
| Best price | Cached; when a level empties, scan to the next non-empty level | Cheap on a dense book; linear in the gap on a sparse one |
| Hot path | No allocation; fills go to a caller-supplied callback | The market layer, which keeps the trade log, does allocate |
| Market orders | Immediate-or-cancel | |
| Self-match | `Allow` (default) or `CancelResting` per trader id | Trader id 0 never self-matches |

## Tests

```bash
ctest --test-dir build --output-on-failure      # or ./build/oms_tests
cmake -S . -B build-asan -G Ninja -DOMS_SANITIZE=ON && cmake --build build-asan -j4 && ./build-asan/oms_tests
```

`tests/test_main.cpp` (126 checks; 122 when built without liburing) covers the book (priority, partial fills, sweeps, cancels, market orders, self-match, pool and id exhaustion), pricing against reference values, the market layer (shared ids, cancel routing, tick-grid and duplicate rejection), the TCP gateway with each backend (see Network gateway), and three golden tests in `tests/golden/`. The golden files were captured once from the original Python implementation of this project, which has since been removed: three 4,000-order limit/cancel streams (about 2,200 fills each, identical fill for fill), the full `--demo` transcript, and a scripted CLI session covering every command and error path. All pass, also under AddressSanitizer + UBSan; the SPSC queue tests (full/empty, wrap-around, batched pop, 1M messages across two threads) and the gateway test also pass under ThreadSanitizer.

## Benchmark

`./build/oms_bench [n_ops] [warmup] [seed]` prints its own hardware, compiler and flags. Latency wraps each operation in `steady_clock::now()` calls; timer overhead (about 16 to 55 ns depending on load) is **not** subtracted. Throughput is a separate pass without per-operation timing.

| Setting | Value |
|---|---|
| Hardware | 13th Gen Intel Core i7-13700H under WSL2 (kernel 6.18.58.1-microsoft-standard-WSL2), CPU frequency not pinned |
| Compiler / flags | g++ 13.3.0, `-O2 -std=c++17 -Wall -Wextra -Wpedantic` |
| Stream | Seed 1, 200,000 warm-up then 2,000,000 measured ops; 65% limit, 30% cancel (11.1% hit a live order), 5% market; prices within about ±50 ticks of the mid |

Median of 5 interleaved runs, before and after the cancel-path fix below:

| Metric | Before | After |
|---|---|---|
| Latency p50, all ops (ns) | 163 | 129 |
| Latency p99 (ns) | 853 | 906 |
| Latency p99.9 (ns) | 2021 | 1744 |
| Cancel p50 (ns) | 277 | 109 |
| Throughput (M orders/s) | 7.85 | 8.43 |

p99 and throughput moved within run-to-run noise (single-run throughput ranged 7.6 to 11.1 M orders/s), so only the p50 and cancel improvements are claimed. Absolute numbers vary with machine load (an earlier, quieter session measured 10.1 M orders/s before and 10.3 after).

**Bottleneck.** `gprof` was uninformative (the engine is header-only and inlined), so per-operation-type latency was used instead: cancels took p50 277 ns versus about 130 ns for limit orders, although 89% of cancels miss (the target is already filled or cancelled) and should be the cheapest path. Restricting cancel ids to the 2,000 most recent dropped the cancel p50 to about 100 ns, pointing at cache misses on random lookups into the 4-byte-per-id table rather than at matching. The best-price scan was ruled out (about 6 steps per scan). Fix: a 1-bit-per-id liveness bitmap checked first.

## Concurrency: lock-free SPSC pipeline

The book stays single-threaded on purpose: one thread owns it, so matching needs no locks and stays deterministic. Concurrency goes around it, as in real matching engines: a gateway thread (decode, risk checks) hands orders to the matching thread through a queue.

`include/oms/spsc_queue.hpp` is a bounded single-producer / single-consumer ring buffer:

- No locks and no CAS. Each index has one writer. The producer writes the slot, then publishes `head_` with a release store; the consumer reads `head_` with an acquire load, so the slot is visible before it is read (and the reverse for `tail_`).
- `head_` and `tail_` sit on separate 64-byte cache lines. Each side keeps a cached copy of the other side's index and reloads it only when the ring looks full or empty.
- `try_pop_n` pops a batch and publishes `tail_` once.

`./build/oms_bench_mt [n_ops] [seed] [producer_cpu] [consumer_cpu] [gateway_rounds]` measures the following. Setup: same machine and compiler as above, threads pinned to two physical cores (`2 4`), 2,000,000 ops, seed 1. Numbers are ranges over runs.

| Test | SPSC (padded) | Mutex + `std::deque` |
|---|---|---|
| Core-to-core round trip, p50 / p99.9 | 185 to 265 ns / 0.3 to 1.5 µs | 0.9 to 1.2 µs / 15 to 56 µs |
| Queue-only throughput, 8-byte messages | 62 to 84 M msgs/s | 5 to 9 M msgs/s |

| Pipeline (orders/s) | No gateway work | Gateway work, 32 rounds (30 to 60 ns per order) |
|---|---|---|
| Single thread (gateway work + book in one loop) | 27 to 36 M | 10 to 16 M |
| SPSC, pop one at a time | 12 to 17 M | 14 to 21 M |
| SPSC, pop in batches of 32 | 20 to 30 M | 16 to 20 M |
| Mutex + deque | 2 to 3.5 M | 2 to 3 M |

Every threaded run ends with the same fill count, best bid/ask and resting-order count as the single-thread run (the benchmark exits non-zero otherwise).

What the numbers show:

- **The lock-free queue beats the mutex queue by about 10x in throughput and about 5x in median round trip.** The mutex queue's tail is 15 to 56 µs because a thread can be descheduled while holding the lock.
- **A queue only pays off when there is work to split.** The book handles an order in about 30 ns, which is close to the cost of handing a message across cores. With no gateway work, one thread wins. When the gateway does about as much work per order as the book, the two stages overlap and the pipeline is 1.3 to 1.8x faster than one thread.
- **Batching matters more than padding here.** When the queue is full, the producer writes the slot right next to the one the consumer just read, so the two cores trade the same data line on every message. Popping 32 at a time keeps the producer a run of slots behind and nearly doubles throughput with no gateway work (12 to 17 M up to 20 to 30 M).
- **False sharing, measured directly:** two threads each `fetch_add` their own counter. With both counters on one cache line this costs 22 to 24 ns per increment; on separate lines it costs 5 to 6.5 ns (about 4x). In the queue itself, padded and unpadded indices were within noise, because the cached indices mean the shared index lines are rarely touched. The template parameter `Padded` keeps both layouts, so this can be re-measured.

## Network gateway: epoll vs io_uring

`include/oms/gateway.hpp` puts a TCP front end on the SPSC pipeline. One I/O thread owns every socket and pushes decoded orders into an `SpscQueue`; the book thread applies them and pushes one ack per order into a second `SpscQueue`; the I/O thread writes the acks back on the connection the order came from. Orders are fixed-size 20-byte binary messages, acks 16 bytes. Two backends, chosen at run time, run the same loop:

- **epoll**: level-triggered, nonblocking sockets, one `recv` per readable socket per wakeup, `send` per connection with pending acks.
- **io_uring** (liburing, optional in CMake): multishot accept, multishot recv into a provided buffer ring (plain recv SQEs if the kernel lacks buffer rings, or with `multishot=0`), one send SQE in flight per connection, and everything prepared in one loop iteration submitted with one `io_uring_enter`. Completions are read from the CQ ring without a syscall.

In `mode=block` the I/O thread sleeps in `epoll_wait` / `io_uring_enter` only when no order is waiting at the book; in `mode=spin` it never sleeps.

`bench/bench_net.cpp` (`oms_bench_net`) runs the gateway and a load generator (`bench/net_client.hpp`, one epoll client thread) over loopback. Each connection sends its own seeded stream with up to `depth` orders in flight; ack round trip is timed client-side from `send()` to receipt of the ack. Syscalls per order are counted at the call sites in the I/O thread (the `io_uring_enter` count matched `strace -f -c -e trace=io_uring_enter` within 0.1% on two runs). Every run checks that each order arrived once, unchanged and in order per connection, and that the book (fills, best bid/ask, resting orders) equals a single-thread replay of the order the book applied them in; it exits non-zero otherwise.

```bash
sudo apt install liburing-dev        # optional; without it only epoll is built
cmake -S . -B build -G Ninja && cmake --build build -j4
P="io_cpu=2 book_cpu=4 client_cpu=6"
./build/oms_bench_net backend=epoll conns=1  orders=100000  depth=1  mode=block $P
./build/oms_bench_net backend=epoll conns=1  orders=100000  depth=1  mode=spin  $P
./build/oms_bench_net backend=epoll conns=8  orders=1000000 depth=16 mode=block $P
./build/oms_bench_net backend=epoll conns=64 orders=1000000 depth=4  mode=block $P
# same four with backend=uring; ThreadSanitizer on WSL needs ASLR off:
cmake -S . -B build-tsan -G Ninja -DCMAKE_CXX_FLAGS=-fsanitize=thread -DCMAKE_EXE_LINKER_FLAGS=-fsanitize=thread
cmake --build build-tsan -j4 && setarch $(uname -m) -R ./build-tsan/oms_tests
```

Setup: 13th Gen Intel Core i7-13700H, WSL2 kernel 6.18.58.1-microsoft-standard-WSL2, g++ 13.3.0 `-O2`, liburing 2.5, I/O thread, book thread and client on three different physical cores. Ranges over 3 interleaved runs per backend:

| Load | Backend | Orders/s | Ack RTT p50 / p99 / p99.9 (µs) | Syscalls per order | I/O thread busy |
|---|---|---|---|---|---|
| 1 conn, depth 1, block | epoll | 11 to 25 K | 23 to 36 / 90 to 215 / 187 to 1272 | 5.3 to 18.2 | 43 to 46% |
| | io_uring | 20 to 24 K | 23 to 25 / 101 to 137 / 210 to 524 | 2.0 | 43 to 45% |
| 1 conn, depth 1, spin | epoll | 113 to 155 K | 3.5 to 4.3 / 8.6 to 21 / 31 to 105 | 26 to 30 | 96% |
| | io_uring | 98 to 123 K | 3.8 to 4.3 / 9.7 to 17 / 35 to 108 | 1.0 | 96% |
| 8 conns, depth 16, block | epoll | 2.79 to 2.81 M | 35 to 41 / 122 to 125 / 254 to 269 | 0.16 to 0.27 | 93 to 94% |
| | io_uring | 1.96 to 2.92 M | 34 to 42 / 143 to 279 / 303 to 1913 | 0.019 to 0.026 | 86 to 92% |
| 64 conns, depth 4, block | epoll | 0.90 to 1.28 M | 170 to 249 / 356 to 783 / 499 to 1348 | 0.65 to 0.75 | 93 to 96% |
| | io_uring | 1.01 to 1.11 M | 207 to 217 / 466 to 609 / 557 to 3305 | 0.058 to 0.069 | 94 to 95% |

All 24 runs passed the replay check.

What the numbers show:

- **io_uring cuts syscalls by about 10x and is not faster here.** Under load the I/O thread is 86 to 96% busy and most of that is kernel time in the TCP stack (for 8 connections about 0.23 to 0.39 s system time against 0.035 to 0.10 s user time per 1M orders, so roughly 230 to 390 ns of kernel work per order). A syscall entry and exit typically costs 100 to 200 ns (not measured here), so removing 0.2 syscalls per order saves an estimated 20 to 40 ns of that. io_uring does the same TCP work, just started from a ring instead of a syscall.
- **Batching already happens on both sides.** At depth 16 one `recv` returns many orders and one `send` carries many acks, so epoll is down to 0.2 syscalls per order before io_uring is involved. More connections with shallower pipelines (64 x 4) mean smaller batches, more syscalls per order and lower throughput for both.
- **Loopback hides the network.** Over loopback the sender's `send` runs the receiver's protocol processing inline, so the cost being measured is TCP on one machine, not NIC interrupts or wire time; io_uring features that matter for real NICs (registered buffers, zero-copy send, SQPOLL) were not tried.
- **Spinning, not the backend, sets the single-order latency.** At depth 1, never sleeping cuts the median round trip from about 25 µs to about 4 µs on both backends; the cost is a core at 96%. In spin mode epoll issues 26 to 30 empty `epoll_wait` calls per order while io_uring issues one `io_uring_enter` (the send) and polls completions in user space, yet throughput is the same or slightly lower with io_uring; the cause was not isolated.
- **Pipelined latency is queueing.** With 128 orders in flight at about 2.8 M orders/s, Little's law gives 128 / 2.8 M ≈ 46 µs, which matches the measured 35 to 41 µs median.
- The io_uring tails (p99.9 up to 1.9 ms and 3.3 ms in one run each) come from single runs on an unpinned-frequency WSL2 VM and were not reproduced in the other runs.

## Limitations

- One book per contract, owned by one thread (see Concurrency for the gateway-to-book SPSC pipeline); the TCP gateway is a loopback benchmark harness (fixed binary format, no authentication, framing or session recovery); no persistence or market-data feed; no order modification and no time-in-force other than market = immediate-or-cancel.
- Prices are on a fixed tick grid per market (0.001 default) and within a band; the live-order pool (65,536 per contract by default) and lifetime id space (about 1M per contract) are fixed at construction. Orders beyond them are rejected, or for the remainder of a partly filled order, dropped with a message.
- One constant sigma and rate for all contracts (no volatility surface); no dividends.
- The best-price scan is linear in the gap between non-empty levels; behaviour on very sparse books was not benchmarked.
- Market orders and self-match policies are covered by unit tests only; the original Python version had neither, so there are no golden outputs for them.
- Benchmarks ran under WSL2 with unpinned CPU frequency on a synthetic, crossing-heavy stream; absolute numbers are noisy and not comparable to bare metal.
- The analytics dashboard is an SVG written by the program itself, not a matplotlib figure; it shows the same four panels with a different look.

## Files

```
include/oms/   order_book.hpp (engine), spsc_queue.hpp (lock-free queue), gateway.hpp (TCP gateway, epoll / io_uring), pricing.hpp, market.hpp, analytics.hpp, simulator.hpp
src/           pricing.cpp, market.cpp, analytics.cpp, simulator.cpp (CLI + demo), main.cpp
tests/         test_main.cpp, golden/ (reference outputs)
bench/         bench.cpp (latency / throughput), bench_spsc.cpp (threaded pipeline), bench_net.cpp (gateway), net_client.hpp (load generator), stream.hpp
CMakeLists.txt Build (options: OMS_SANITIZE, OMS_URING)
```
