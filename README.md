# Options Market Simulator

A C++17 limit order book for options contracts with Black-Scholes fair-value reference pricing. No dependencies beyond a C++17 compiler and CMake.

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

`tests/test_main.cpp` (79 checks) covers the book (priority, partial fills, sweeps, cancels, market orders, self-match, pool and id exhaustion), pricing against reference values, the market layer (shared ids, cancel routing, tick-grid and duplicate rejection), and three golden tests in `tests/golden/`. The golden files were captured once from the original Python implementation of this project, which has since been removed: three 4,000-order limit/cancel streams (about 2,200 fills each, identical fill for fill), the full `--demo` transcript, and a scripted CLI session covering every command and error path. All pass, also under AddressSanitizer + UBSan.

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

## Limitations

- One book per contract, single-threaded; no persistence, network layer or market-data feed; no order modification and no time-in-force other than market = immediate-or-cancel.
- Prices are on a fixed tick grid per market (0.001 default) and within a band; the live-order pool (65,536 per contract by default) and lifetime id space (about 1M per contract) are fixed at construction. Orders beyond them are rejected, or for the remainder of a partly filled order, dropped with a message.
- One constant sigma and rate for all contracts (no volatility surface); no dividends.
- The best-price scan is linear in the gap between non-empty levels; behaviour on very sparse books was not benchmarked.
- Market orders and self-match policies are covered by unit tests only; the original Python version had neither, so there are no golden outputs for them.
- Benchmarks ran under WSL2 with unpinned CPU frequency on a synthetic, crossing-heavy stream; absolute numbers are noisy and not comparable to bare metal.
- The analytics dashboard is an SVG written by the program itself, not a matplotlib figure; it shows the same four panels with a different look.

## Files

```
include/oms/   order_book.hpp (engine), pricing.hpp, market.hpp, analytics.hpp, simulator.hpp
src/           pricing.cpp, market.cpp, analytics.cpp, simulator.cpp (CLI + demo), main.cpp
tests/         test_main.cpp, golden/ (reference outputs)
bench/         bench.cpp (latency / throughput)
CMakeLists.txt Build (option: OMS_SANITIZE)
```
