// Price-time priority limit order book. Header-only, no heap allocation after
// construction. Prices are integer ticks; see README for the data layout.
#pragma once
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <vector>

namespace oms {

using OrderId  = std::uint32_t;  // 1-based, assigned sequentially; 0 = none
using Price    = std::int32_t;   // ticks, valid range [0, Config::max_price]
using Qty      = std::uint32_t;
using TraderId = std::uint32_t;  // 0 = anonymous (never self-matches)

enum class Side : std::uint8_t { Buy, Sell };
enum class SelfMatch : std::uint8_t {
    Allow,         // same trader may trade with itself (matches the Python reference)
    CancelResting  // resting order of the same trader is cancelled, matching continues
};
enum class Status : std::uint8_t {
    Ok,
    Rejected,  // bad price/qty or id space exhausted; no id consumed, nothing done
    PoolFull   // matching done, but the unfilled remainder could not rest
};

struct Fill {
    OrderId buy_id;
    OrderId sell_id;
    Price   price;  // always the resting order's price
    Qty     qty;
};

struct Config {
    Price         max_price = 20000;     // ticks 0..max_price get a level each
    std::uint32_t max_live  = 1u << 20;  // resting orders at one time
    std::uint32_t max_ids   = 1u << 22;  // orders accepted over the book's lifetime
    SelfMatch     self_match = SelfMatch::Allow;
};

struct Result {
    OrderId id;
    Qty     filled;
    Qty     resting;
    Status  status;
};

class OrderBook {
public:
    explicit OrderBook(const Config& cfg = Config{})
        : cfg_(cfg),
          pool_(std::size_t(cfg.max_live) + 1),
          id_to_slot_(std::size_t(cfg.max_ids) + 1, 0),
          live_bits_(std::size_t(cfg.max_ids) / 64 + 1, 0),
          bids_(std::size_t(cfg.max_price) + 1),
          asks_(std::size_t(cfg.max_price) + 1) {
        if (cfg.max_price < 1) throw std::invalid_argument("max_price");
        // slot 0 is the null slot; slots 1..max_live form the free list
        for (std::uint32_t i = 1; i <= cfg.max_live; ++i)
            pool_[i].next = (i == cfg.max_live) ? 0 : i + 1;
        free_head_ = 1;
        best_bid_  = -1;
        best_ask_  = cfg.max_price + 1;
    }

    // Limit order: matches against the opposite side, rests the remainder.
    template <class OnFill>
    Result limit(Side side, Price price, Qty qty, TraderId trader, OnFill&& on_fill) {
        if (qty == 0 || price < 0 || price > cfg_.max_price || next_id_ > cfg_.max_ids)
            return {0, 0, 0, Status::Rejected};
        const OrderId id = next_id_++;
        Qty remaining = match(side, price, qty, id, trader, on_fill);
        Qty resting = 0;
        Status st = Status::Ok;
        if (remaining) {
            if (free_head_ == 0) st = Status::PoolFull;
            else { rest(side, price, remaining, id, trader); resting = remaining; }
        }
        return {id, qty - remaining, resting, st};
    }

    // Market order: immediate-or-cancel; unfilled remainder is discarded.
    template <class OnFill>
    Result market(Side side, Qty qty, TraderId trader, OnFill&& on_fill) {
        if (qty == 0 || next_id_ > cfg_.max_ids) return {0, 0, 0, Status::Rejected};
        const OrderId id = next_id_++;
        const Price lim = side == Side::Buy ? cfg_.max_price : 0;
        Qty remaining = match(side, lim, qty, id, trader, on_fill);
        return {id, qty - remaining, 0, Status::Ok};
    }

    // O(1): id -> slot -> unlink from the level's list.
    bool cancel(OrderId id) {
        if (id == 0 || id > cfg_.max_ids) return false;
        // 1 bit per id (fits in L2): dead ids never touch the 4 B/id table
        if (!(live_bits_[id >> 6] >> (id & 63) & 1)) return false;
        const std::uint32_t s = id_to_slot_[id];
        const Node& n = pool_[s];
        const Side side = n.side;
        const Price p = n.price;
        unlink(s);
        if (side == Side::Buy) { if (p == best_bid_ && !bids_[p].head) advance_bid(); }
        else                   { if (p == best_ask_ && !asks_[p].head) advance_ask(); }
        return true;
    }

    bool  has_bid() const { return best_bid_ >= 0; }
    bool  has_ask() const { return best_ask_ <= cfg_.max_price; }
    Price best_bid() const { return best_bid_; }  // -1 when empty
    Price best_ask() const { return best_ask_; }  // max_price+1 when empty
    std::uint32_t live_orders() const { return live_; }
    OrderId last_id() const { return next_id_ - 1; }

    // Total resting qty at a price (walks the level; for tests/inspection).
    Qty qty_at(Side side, Price p) const {
        if (p < 0 || p > cfg_.max_price) return 0;
        const Level& lv = (side == Side::Buy ? bids_ : asks_)[p];
        Qty t = 0;
        for (std::uint32_t s = lv.head; s; s = pool_[s].next) t += pool_[s].qty;
        return t;
    }

    // Top n non-empty levels from the best price outward: out[i] = {price, total qty}.
    // Returns how many were written. For display and tests, not the hot path.
    std::size_t depth(Side side, std::size_t n, std::pair<Price, Qty>* out) const {
        std::size_t k = 0;
        if (side == Side::Buy) {
            for (Price p = best_bid_; p >= 0 && k < n; --p)
                if (bids_[p].head) out[k++] = {p, qty_at(Side::Buy, p)};
        } else {
            for (Price p = best_ask_; p <= cfg_.max_price && k < n; ++p)
                if (asks_[p].head) out[k++] = {p, qty_at(Side::Sell, p)};
        }
        return k;
    }

    Price max_price() const { return cfg_.max_price; }
    std::uint32_t max_live() const { return cfg_.max_live; }

private:
    struct Node {
        OrderId       id = 0;
        Price         price = 0;
        Qty           qty = 0;  // remaining
        TraderId      trader = 0;
        std::uint32_t prev = 0, next = 0;
        Side          side = Side::Buy;
    };
    struct Level { std::uint32_t head = 0, tail = 0; };

    void rest(Side side, Price price, Qty qty, OrderId id, TraderId trader) {
        const std::uint32_t s = free_head_;
        Node& n = pool_[s];
        free_head_ = n.next;
        n.id = id; n.price = price; n.qty = qty; n.trader = trader; n.side = side;
        Level& lv = (side == Side::Buy ? bids_ : asks_)[price];
        n.next = 0;
        n.prev = lv.tail;
        if (lv.tail) pool_[lv.tail].next = s; else lv.head = s;
        lv.tail = s;
        id_to_slot_[id] = s;
        live_bits_[id >> 6] |= std::uint64_t(1) << (id & 63);
        ++live_;
        if (side == Side::Buy) { if (price > best_bid_) best_bid_ = price; }
        else                   { if (price < best_ask_) best_ask_ = price; }
    }

    // Remove slot s from its level and return it to the free list.
    // Does not touch best_bid_/best_ask_.
    void unlink(std::uint32_t s) {
        Node& n = pool_[s];
        Level& lv = (n.side == Side::Buy ? bids_ : asks_)[n.price];
        if (n.prev) pool_[n.prev].next = n.next; else lv.head = n.next;
        if (n.next) pool_[n.next].prev = n.prev; else lv.tail = n.prev;
        id_to_slot_[n.id] = 0;
        live_bits_[n.id >> 6] &= ~(std::uint64_t(1) << (n.id & 63));
        n.next = free_head_;
        free_head_ = s;
        --live_;
    }

    void advance_bid() {
        Price p = best_bid_;
        while (p >= 0 && !bids_[p].head) --p;
        best_bid_ = p;
    }
    void advance_ask() {
        Price p = best_ask_;
        while (p <= cfg_.max_price && !asks_[p].head) ++p;
        best_ask_ = p;
    }

    // Matches an aggressor against the opposite side; returns unfilled qty.
    template <class OnFill>
    Qty match(Side side, Price limit, Qty remaining, OrderId id, TraderId trader, OnFill& on_fill) {
        const bool buy = side == Side::Buy;
        while (remaining) {
            const Price best = buy ? best_ask_ : best_bid_;
            if (buy ? (best > limit) : (best < limit)) break;  // empty side also breaks (sentinels)
            Level& lv = (buy ? asks_ : bids_)[best];
            while (remaining && lv.head) {
                const std::uint32_t s = lv.head;
                Node& n = pool_[s];
                if (cfg_.self_match == SelfMatch::CancelResting && trader && n.trader == trader) {
                    unlink(s);
                    continue;
                }
                const Qty q = std::min(remaining, n.qty);
                on_fill(buy ? Fill{id, n.id, n.price, q} : Fill{n.id, id, n.price, q});
                remaining -= q;
                n.qty -= q;
                if (n.qty == 0) unlink(s);
            }
            if (!lv.head) { if (buy) advance_ask(); else advance_bid(); }
        }
        return remaining;
    }

    Config                     cfg_;
    std::vector<Node>          pool_;
    std::vector<std::uint32_t> id_to_slot_;
    std::vector<std::uint64_t> live_bits_;
    std::vector<Level>         bids_, asks_;
    std::uint32_t              free_head_ = 0;
    std::uint32_t              live_ = 0;
    OrderId                    next_id_ = 1;
    Price                      best_bid_, best_ask_;
};

}  // namespace oms
