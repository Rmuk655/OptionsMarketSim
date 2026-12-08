#include "oms/pricing.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace oms {

namespace {
inline double norm_cdf(double x) { return 0.5 * std::erfc(-x / std::sqrt(2.0)); }
}  // namespace

double bs_price(double S, double K, double T, double r, double sigma, OptType t) {
    if (T <= 0) return t == OptType::Call ? std::max(S - K, 0.0) : std::max(K - S, 0.0);
    const double sq = sigma * std::sqrt(T);
    const double d1 = (std::log(S / K) + (r + 0.5 * sigma * sigma) * T) / sq;
    const double d2 = d1 - sq;
    if (t == OptType::Call) return S * norm_cdf(d1) - K * std::exp(-r * T) * norm_cdf(d2);
    return K * std::exp(-r * T) * norm_cdf(-d2) - S * norm_cdf(-d1);
}

Greeks bs_greeks(double S, double K, double T, double r, double sigma, OptType t, double h) {
    auto f = [&](double s, double tt, double sg) { return bs_price(s, K, tt, r, sg, t); };
    const double f0 = f(S, T, sigma);
    const double up = f(S + h * S, T, sigma), dn = f(S - h * S, T, sigma);
    Greeks g;
    g.delta = (up - dn) / (2 * h * S);
    g.gamma = (up - 2 * f0 + dn) / ((h * S) * (h * S));
    g.theta = f(S, std::max(T - 1.0 / 365, 1e-6), sigma) - f0;
    g.vega  = (f(S, T, sigma + 0.01) - f(S, T, sigma - 0.01)) / 0.02 / 100;
    return g;
}

double implied_vol(double mkt, double S, double K, double T, double r, OptType t, double tol,
                   int max_iter) {
    double lo = 1e-6, hi = 5.0;
    const double nan = std::numeric_limits<double>::quiet_NaN();
    if (bs_price(S, K, T, r, lo, t) > mkt) return nan;
    if (bs_price(S, K, T, r, hi, t) < mkt) return nan;
    for (int i = 0; i < max_iter; ++i) {
        const double mid = 0.5 * (lo + hi);
        const double v = bs_price(S, K, T, r, mid, t);
        if (std::fabs(v - mkt) < tol) return mid;
        if (v < mkt) lo = mid; else hi = mid;
    }
    return 0.5 * (lo + hi);
}

}  // namespace oms
