// Session analytics for one contract: summary statistics and a 4-panel SVG dashboard.
#pragma once
#include "oms/market.hpp"

namespace oms {

struct SessionStats {
    std::size_t n = 0;
    unsigned long long volume = 0;
    double mean_edge = 0, max_edge = 0, min_edge = 0, pct_above_fv = 0;
};

SessionStats session_stats(const std::vector<Trade>& trades);

// Panels: trade price vs fair value, edge histogram, cumulative edge, implied vol per trade.
// Returns false if the book has no trades or the file cannot be written.
bool write_analytics_svg(const ContractBook& book, double r, double sigma, const char* path);

}  // namespace oms
