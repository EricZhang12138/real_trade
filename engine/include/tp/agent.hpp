#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "tp/types.hpp"
#include "tp/config.hpp"
#include "tp/rng.hpp"

namespace tp {

struct LevelView { Price px = 0; Qty qty = 0; };

// One resting order as anyone may see it at data level 3. Never who owns it:
// a player knows its own orders by their ids. In an Observation every id, here
// and in own_orders, is the scrambled one (tp/id_mask.hpp); an agent cancels by
// the id it was shown.
struct OrderView { OrderId id = 0; Price px = 0; Qty qty = 0; };

// The book, cut to a data level (docs/data-levels-design.md):
//   1  the best price on each side, with its size
//   2  every price, with the total size resting there
//   3  that, and every resting order on its own
struct BookSnapshot {
    int level = 2;
    std::vector<LevelView> bids;   // best first (descending price)
    std::vector<LevelView> asks;   // best first (ascending price)
    std::vector<OrderView> bid_orders;   // level 3 only: best price first, then first in the queue first
    std::vector<OrderView> ask_orders;
};

struct OpenOrder {
    OrderId id = 0;
    Side    side = Side::Buy;
    Price   px = 0;
    Qty     qty_open = 0;
};

// Everything an agent sees for one step. Plain owned data, no engine pointers,
// so the same interface later serializes across a process boundary unchanged.
// There is no price signal in here: the fair price is hidden from every player,
// who has only the book and the trades to go on (docs/hidden-price-design.md).
// What reaches a player of a Trade is its price, size and taker_side, never who
// traded (kit/src/bindings.cpp, arena/protocol.py).
struct Observation {
    std::int64_t step = 0;
    std::int64_t steps_remaining = 0;
    BookSnapshot book;                     // identical for every agent this step; cut to the match's data level
    std::vector<Trade> recent_trades;      // trades from the last recent_trades_k steps
    Qty   position = 0;
    Cash  cash = 0;
    std::vector<OpenOrder> own_orders;
};

struct NewOrder {
    Side      side = Side::Buy;
    OrderType type = OrderType::Limit;
    Price     px = 0;                      // ignored for Market; the worst acceptable price for Ioc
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

// One fill of your own order (either side of the trade).
struct Fill {
    OrderId oid = 0;                       // your order
    Side    side = Side::Buy;              // your side
    Price   px = 0;
    Qty     qty = 0;
};

// Tier L1 wake-up (docs/l1-event-wakeups-design.md): everything that happened
// since this agent last ran, as one batch. Only the kinds in its wake_mask()
// are ever filled in.
struct Wake {
    std::vector<Trade>        trades;      // public trades
    std::vector<Fill>         fills;       // your own fills
    std::vector<RejectRecord> rejects;     // your own refused orders
    bool empty() const { return trades.empty() && fills.empty() && rejects.empty(); }
};
enum WakeKind : unsigned { kWakeTrade = 1, kWakeFill = 2, kWakeReject = 4 };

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

    // Tier L1 wake-ups, opt-in: the WakeKinds this agent wants to be woken for
    // between ticks (0 = ticks only), and the callback that handles them. Read
    // once, after on_match_start. L0 never calls either.
    virtual unsigned wake_mask() { return 0; }
    virtual Action   on_wake(const Observation&, const Wake&, Rng&) { return {}; }

    // Tier L1: true = this agent models outside order flow, so its orders land
    // at a random time within the tick instead of after a reaction latency.
    virtual bool random_arrival() const { return false; }

    // House bots only: > 0 = this agent's own position limit, in place of the
    // match's. The house market maker and informed traders need room to follow
    // the price wherever it goes. Read once, after on_match_start (L0 and L1).
    virtual Qty position_limit() const { return 0; }
};

} // namespace tp
