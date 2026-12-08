// Options Market Simulator: interactive CLI, or --demo for the seeded automated demo.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>

#include "oms/simulator.hpp"

int main(int argc, char** argv) {
    std::string underlying = "AAPL";
    double spot = 150.0, sigma = 0.20, rate = 0.05;
    bool demo = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--demo") { demo = true; continue; }
        if (i + 1 >= argc || (a != "--underlying" && a != "--spot" && a != "--sigma" && a != "--rate")) {
            std::fprintf(stderr, "usage: oms_sim [--demo] [--underlying S] [--spot X] [--sigma X] [--rate X]\n");
            return 2;
        }
        const char* v = argv[++i];
        if (a == "--underlying") underlying = v;
        else (a == "--spot" ? spot : a == "--sigma" ? sigma : rate) = std::atof(v);
    }
    try {
        if (demo) { oms::run_demo(stdout); return 0; }
        oms::OptionsMarket market(underlying, spot, rate, sigma);
        oms::run_cli(market, stdin);
    } catch (const std::invalid_argument& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 2;
    }
    return 0;
}
