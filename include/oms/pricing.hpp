// Black-Scholes pricing, implied-vol solver and Greeks. Independent of the
// order book.
#pragma once
#include <cstdint>

namespace oms {

enum class OptType : std::uint8_t { Call, Put };

struct Greeks { double delta, gamma, theta, vega; };

double bs_price(double S, double K, double T, double r, double sigma, OptType t);
// Finite-difference Greeks (theta per day, vega per 1% vol).
Greeks bs_greeks(double S, double K, double T, double r, double sigma, OptType t, double h = 0.01);
// Bisection solver; returns NaN if the price is outside [price(1e-6), price(5.0)].
double implied_vol(double mkt_price, double S, double K, double T, double r, OptType t,
                   double tol = 1e-6, int max_iter = 200);

struct Contract {
    double  strike;
    double  expiry;  // years
    OptType type;
};

}  // namespace oms
