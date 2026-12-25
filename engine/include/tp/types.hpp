#pragma once
#include <cstdint>

// Core domain types and the deterministic integer helpers that the whole
// replay path is built on. No floating point here or anywhere it can feed an
// outcome (see docs/core-simulator-design.md section 2).

namespace tp {

using Price   = std::int64_t;   // ticks
using Qty     = std::int64_t;   // always > 0 for live orders
using AgentId = std::int32_t;
using OrderId = std::int64_t;
using Seq     = std::int64_t;   // the "time" in price-time priority
using Cash    = std::int64_t;   // price * qty units

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };
// Ioc = a limit order that never rests: it takes what it can at its price or
// better, and the remainder is dropped. Used by the house informed and noise
// traders, so they never pay more than they meant to and leave nothing behind
// in the book. On the L2 wire anyone may send one; the Python kit and the arena
// offer players Limit and Market only, for now.
enum class OrderType : std::uint8_t { Limit = 0, Market = 1, Ioc = 2 };

inline Side opposite(Side s) { return s == Side::Buy ? Side::Sell : Side::Buy; }

struct Order {
    OrderId   id = 0;
    AgentId   owner = 0;
    Side      side = Side::Buy;
    OrderType type = OrderType::Limit;
    Price     px = 0;          // unused for Market orders
    Qty       qty_open = 0;
    Seq       seq = 0;
};

struct Trade {
    Seq     seq = 0;
    Price   px = 0;
    Qty     qty = 0;
    AgentId buyer = 0;
    AgentId seller = 0;
    OrderId maker = 0;         // resting order
    OrderId taker = 0;         // incoming order
    Side    taker_side = Side::Buy;   // the incoming order's side: Buy = someone lifted an ask
    // 1, 2, 3, ... counting trades only: what players are shown as a trade's
    // `.seq`. `seq` above also counts every accepted order, so the gaps in it
    // gave away orders that left no other trace (docs/order-numbers-design.md).
    // It stays in the log; players never see it.
    Seq     number = 0;
};

inline std::int64_t clamp_i(std::int64_t v, std::int64_t lo, std::int64_t hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

// Division by a positive denominator with round-half-to-even. A single fixed,
// portable rounding rule keeps the fixed-point market model deterministic.
inline std::int64_t round_div(std::int64_t num, std::int64_t den) {
    std::int64_t q = num / den;
    std::int64_t r = num - q * den;       // truncated remainder (sign of num)
    if (r < 0) { q -= 1; r += den; }      // convert to floor division: 0 <= r < den
    const std::int64_t twice = 2 * r;
    if (twice > den) q += 1;
    else if (twice == den && (q & 1)) q += 1;   // tie -> round to even
    return q;
}

} // namespace tp
