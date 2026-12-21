#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "tp/types.hpp"
#include "tp/config.hpp"
#include "tp/rng.hpp"

namespace tp {

struct LevelView { Price px = 0; Qty qty = 0; };

struct BookSnapshot {
    std::vector<LevelView> bids;   // best first (descending price)
    std::vector<LevelView> asks;   // best first (ascending price)
};

struct OpenOrder {
    OrderId id = 0;
    Side    side = Side::Buy;
    Price   px = 0;
    Qty     qty_open = 0;
};

// Everything an agent sees for one step. Plain owned data, no engine pointers,
// so the same interface later serializes across a process boundary unchanged.
struct Observation {
    std::int64_t step = 0;
    std::int64_t steps_remaining = 0;
    BookSnapshot book;                     // identical for every agent this step
    std::vector<Trade> recent_trades;      // trades from the last recent_trades_k steps
    Price signal = 0;                      // this agent's noisy estimate of fair value
    Qty   position = 0;
    Cash  cash = 0;
    std::vector<OpenOrder> own_orders;
};

struct NewOrder {
    Side      side = Side::Buy;
    OrderType type = OrderType::Limit;
    Price     px = 0;                      // ignored for Market
    Qty       qty = 0;
};

struct Action {
    std::vector<NewOrder> orders;          // applied after cancels, in order
    std::vector<OrderId>  cancels;
};

struct RejectRecord {
    AgentId agent = 0;
    int     reason = 0;                    // 1 = position limit
    Side    side = Side::Buy;
    Price   px = 0;
    Qty     qty = 0;
};

struct AgentOutcome {
    AgentId     id = 0;
    std::string name;
    Qty         position = 0;
    Cash        cash = 0;
    Cash        pnl = 0;                   // cash + position * final_fair
    int         rank = 0;                  // 1 = best
    Qty         maker_volume = 0;          // qty filled as maker (liquidity provided)
    Cash        spread_earned = 0;         // maker edge vs. fair, summed
};

struct MatchResult {
    Price                     final_fair = 0;
    std::int64_t              total_volume = 0;
    std::vector<AgentOutcome> outcomes;    // sorted by rank
    std::uint64_t             log_hash = 0;
};

class Agent {
public:
    virtual ~Agent() = default;
    virtual void   on_match_start(const MatchConfig&, AgentId) {}
    virtual Action act(const Observation&, Rng&) = 0;   // Rng = this agent's own sub-stream
    virtual void   on_match_end(const MatchResult&) {}

    // Tier L1 Phase C [D-C3]: the metered compute cost of the last act() in
    // virtual ns, or -1 if this agent is unmetered (house bots, Phase-B
    // strategies) — the driver then falls back to the declared latency.
    virtual std::int64_t last_compute_ns() { return -1; }
};

} // namespace tp
