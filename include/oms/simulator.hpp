// Interactive command loop and the seeded automated demo.
#pragma once
#include <cstdio>

#include "oms/market.hpp"

namespace oms {

// Reads commands from `in` until quit/EOF; all output goes to the market's FILE*.
void run_cli(OptionsMarket& market, std::FILE* in);
// Seeded demo on a fresh AAPL market (spot 150); writes market_analytics.svg in the current directory.
void run_demo(std::FILE* out);

}  // namespace oms
