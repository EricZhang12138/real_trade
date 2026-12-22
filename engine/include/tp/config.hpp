#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "tp/types.hpp"

namespace tp {

struct BotSpec {
    enum class Kind : std::uint8_t { Quoter, Noise };
    Kind        kind = Kind::Noise;
    std::string name;

    // Quoter (market maker) params
    Qty   quote_size     = 5;
    Price half_spread    = 30;
    Price inventory_skew = 1;    // ticks the mid is shifted per unit of inventory

    // Noise trader params
    int arrival_pct    = 50;     // percent chance of acting each step
    Qty max_order_size = 5;
};

// Every tunable market rule lives here (serialized into each match log header).
// Values are illustrative M1 defaults to be tuned in the M2 playtest.
struct MatchConfig {
    std::uint64_t seed = 1;
    std::int64_t  num_steps = 2000;

    // Market model (fixed-point; prices in ticks)
    Price mu   = 10000;          // long-run mean / band center
    Price fmin = 8000;
    Price fmax = 12000;
    std::int64_t kappa_num = 1;  // mean-reversion rate = kappa_num / kappa_den
    std::int64_t kappa_den = 100;
    std::int64_t shock_sigma  = 20;
    std::int64_t signal_sigma = 50;

    // Risk
    Qty position_limit = 100;

    // Order validation (reject reason 2 outside these). The px/qty bounds keep
    // the per-order products in range: notional = px*qty <= 1e12, and the
    // position-limit sum in passes_limit cannot wrap. The OTHER factors feeding
    // int64 outcomes — fee_bps and position_limit — are NOT px/qty, so these
    // bounds don't cover them; both are mutable from the Python binding and are
    // bounded separately by clamp_config() (below). px bounds apply to Limit
    // orders only (Market ignores px).
    Price px_min = 1;
    Price px_max = 1'000'000;
    Qty   qty_max = 1'000'000;

    // Fees in basis points of notional (0 = none)
    std::int64_t maker_fee_bps = 0;
    std::int64_t taker_fee_bps = 0;

    int recent_trades_k = 10;    // how many steps of trades an agent observes

    std::vector<BotSpec> bots;
};

MatchConfig default_config(std::uint64_t seed);

// Safe ceilings for the knobs that sit outside the px/qty validation envelope
// but still feed int64 outcome math. Applied by clamp_config() at MatchCore
// construction (the one choke point every tier passes through), so a config
// coming from the Python binding — the only mutation path for these — cannot
// overflow notional*fee_bps or the position-limit sum. Far above any sane
// season value, so in-range defaults (and the pinned goldens) are untouched.
inline constexpr std::int64_t kMaxFeeBps        = 10'000;               // 100% of notional
inline constexpr std::int64_t kMaxPositionLimit = 1'000'000'000'000LL;  // 1e12 units

void clamp_config(MatchConfig& cfg);

} // namespace tp
