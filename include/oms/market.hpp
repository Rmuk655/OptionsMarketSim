// Multi-contract options exchange built on oms::OrderBook: contract symbols,
// Black-Scholes fair-value tagging of every trade, option chain, spot updates.
// The matching engine itself stays integer-tick and allocation-free; this layer
// converts dollar prices to ticks and keeps the trade log (it may allocate).
#pragma once
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "oms/order_book.hpp"
#include "oms/pricing.hpp"

namespace oms {

struct Trade {
    OrderId buy_id = 0, sell_id = 0;  // market-wide order ids (shared across contracts)
    double  price = 0;                // dollars
    Qty     qty = 0;
    double  timestamp = 0;            // seconds since the Unix epoch
    double  fair_value = 0;           // Black-Scholes at the spot when the order arrived
    double  spot_at_trade = 0;
    double  edge() const { return price - fair_value; }
};

struct MarketConfig {
    double        ticks_per_unit = 1000;  // 1 tick = 0.001 dollars; prices must lie on this grid
    double        band_multiple  = 3;     // price band = band_multiple * max(spot, strike)
    std::uint32_t max_live       = 1u << 16;  // resting orders per contract
    std::uint32_t max_ids        = 1u << 20;  // orders accepted per contract over its lifetime
};

struct DepthLevel { double price; Qty qty; };

class ContractBook {
public:
    ContractBook(const std::string& underlying, const Contract& spec, double spot, const MarketConfig& cfg);

    const std::string& symbol() const { return symbol_; }
    const Contract&    spec() const { return spec_; }
    const std::vector<Trade>& trades() const { return trades_; }

    double fair_value(double spot, double r, double sigma) const;
    Greeks greeks(double spot, double r, double sigma) const;

    std::optional<double> best_bid() const;
    std::optional<double> best_ask() const;
    std::optional<double> spread() const;  // rounded to 4 dp like the Python version
    std::optional<double> mid() const;
    void depth(std::size_t levels, std::vector<DepthLevel>& bids, std::vector<DepthLevel>& asks) const;
    std::uint32_t live_orders() const { return book_.live_orders(); }

    void display(std::FILE* out, double spot, double r, double sigma) const;

private:
    friend class OptionsMarket;
    // Throws std::invalid_argument for a bad price/qty. Appends new trades to `fresh`.
    // Returns the number of contracts that could not rest because the pool was full.
    Qty submit(OrderId gid, Side side, double price, Qty qty, double spot, double r, double sigma,
               std::vector<Trade>& fresh);
    bool cancel_local(OrderId local) { return book_.cancel(local); }
    Price to_ticks(double price) const;

    std::string  symbol_;
    Contract     spec_;
    double       tpu_;
    OrderBook    book_;
    std::vector<OrderId> gids_;  // local id -> market-wide id (index 0 unused)
    std::vector<Trade>   trades_;
};

class OptionsMarket {
public:
    OptionsMarket(std::string underlying, double spot, double r = 0.05, double sigma = 0.20,
                  std::FILE* out = stdout, MarketConfig cfg = {});

    const std::string& underlying() const { return underlying_; }
    double spot() const { return spot_; }
    double rate() const { return r_; }
    double sigma() const { return sigma_; }
    std::FILE* out() const { return out_; }

    // opt_type is "call" or "put". Throws std::invalid_argument on bad input.
    const ContractBook& add_contract(double strike, double expiry_years, const std::string& opt_type);
    const ContractBook* book(const std::string& symbol) const;
    const std::vector<std::unique_ptr<ContractBook>>& books() const { return books_; }

    // Returns the trades this order produced. Unknown symbol prints a message and returns {}.
    // Throws std::invalid_argument for a bad price/qty. `verbose` prints each trade.
    std::vector<Trade> submit_order(const std::string& symbol, Side side, double price, Qty qty,
                                    bool verbose = true);
    bool cancel(OrderId id);
    void update_spot(double new_spot);
    void show_book(const std::string& symbol) const;
    void show_chain() const;

private:
    std::string underlying_;
    double spot_, r_, sigma_;
    std::FILE* out_;
    MarketConfig cfg_;
    std::vector<std::unique_ptr<ContractBook>> books_;
    std::unordered_map<std::string, std::size_t> index_;
    struct Owner { std::uint32_t book; OrderId local; };
    std::vector<Owner> owners_;  // market-wide id -> (book, local id); index 0 unused
};

std::string contract_symbol(const std::string& underlying, const Contract& c);

}  // namespace oms
