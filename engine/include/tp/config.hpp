#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "tp/types.hpp"

namespace tp {

// The house bots (tp/bots.hpp). Only the informed trader trades on the fair price.
struct BotSpec {
    enum class Kind : std::uint8_t { Quoter, Noise, Informed };
    Kind        kind = Kind::Noise;
    std::string name;

    // Quoter (market maker): a ladder of quotes around a centre that starts at
    // the opening price and moves against its inventory.
    Qty   quote_size     = 5;    // per level
    Price half_spread    = 30;   // centre to the best quote
    Price inventory_skew = 4;    // ticks the centre moves per unit of inventory
    int   levels         = 3;    // quotes per side, inventory_skew * quote_size apart

    // Noise and informed traders: how often they act and how much they take
    int arrival_pct    = 50;     // percent chance of acting each step
    Qty max_order_size = 5;      // order size is 1..max_order_size

    // Noise trader: it never trades further than this from the fair price.
    // Without it, a player could clear the book and leave a sell order at
    // 1,000,000 for the noise traders to hit.
    Price collar = 200;

    // Informed trader: acts only on quotes that are wrong by at least this much
    Price edge = 10;

    // 0 = the match's position limit. The market maker and the informed traders
    // get more, so they can follow the price wherever it goes.
    Qty position_limit = 0;
};

// Every tunable market rule lives here (serialized into each match log header).
// Values are illustrative M1 defaults to be tuned in the M2 playtest.
struct MatchConfig {
    std::uint64_t seed = 1;
    std::int64_t  num_steps = 2000;

    // Market model (fixed-point; prices in ticks). By default the fair price is
    // a random walk inside [fmin, fmax]: where it is now is the best guess of
    // where it ends, so knowing it is worth something. A pull back to mu
    // (kappa_num > 0) is still available, but then mu itself is the value and
    // the informed traders, who trade away from it, lose money.
    Price mu   = 10000;          // opening price (public)
    Price fmin = 8000;
    Price fmax = 12000;
    std::int64_t kappa_num = 0;  // pull toward mu per step = kappa_num / kappa_den (0 = none)
    std::int64_t kappa_den = 100;
    std::int64_t shock_sigma  = 20;

    // Risk
    Qty position_limit = 100;
    // A different limit for particular seats, by seat number (0 or missing =
    // position_limit). For house bots that join an L2 match as programs: there
    // the engine cannot ask the bot, as L0 and L1 do (Agent::position_limit),
    // and the replay of a tape has to come out the same.
    std::vector<Qty> seat_limits;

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

    // How much of the book every player in the match is shown
    // (docs/data-levels-design.md): 1 = the best bid and ask, 2 = every price
    // with its total size, 3 = every resting order as well. It changes what
    // players see, never how orders match, and the log records the whole book
    // by price whatever it is.
    int data_level = 2;

    std::vector<BotSpec> bots;
};

MatchConfig default_config(std::uint64_t seed);

// A match seed nobody chose: 62 random bits from the operating system, as the
// arena draws them. Whoever has a match's seed can work out its hidden price,
// so a real-time match draws its seed inside the program that runs it and
// shows it only when the match is over (docs/l2a-fence-design.md, D-F9).
std::uint64_t fresh_seed();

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
