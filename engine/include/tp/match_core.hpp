#pragma once
#include <cstdint>
#include <utility>
#include <vector>
#include "tp/agent.hpp"
#include "tp/book.hpp"
#include "tp/config.hpp"

namespace tp {

// Per-agent running state the matcher mutates. position/cash settle the match;
// open_* track resting exposure for the position-limit check; the maker_* fields
// feed the market-making board.
struct AgentState {
    Qty  position = 0;
    Cash cash = 0;
    Qty  open_buy = 0;        // resting buy-side exposure
    Qty  open_sell = 0;       // resting sell-side exposure
    Qty  maker_volume = 0;    // qty filled as the maker (liquidity provided)
    Cash spread_earned = 0;   // maker edge vs. the current fair, summed
};

// One sequenced inbound message: an authoritative (ts, seq) assigned by the
// driver, plus the order or cancel it carries. This is the seam every execution
// tier shares — the driver decides *when* a message is sequenced (lock-step
// shuffle in L0, virtual-time in L1, wall-clock in L2); the core only applies
// messages in the order it is handed them.
struct SeqMsg {
    std::int64_t ts = 0;
    Seq          seq = 0;
    AgentId      agent = 0;
    bool         is_cancel = false;
    NewOrder     order{};        // valid when !is_cancel
    OrderId      cancel_id = 0;  // valid when is_cancel
};

// One resting order as a message left it: just added, partly filled, or gone
// (open == 0). What the public order-by-order feed is made of
// (docs/data-levels-design.md); it has no owner on it.
struct BookChange {
    OrderId id = 0;
    Side    side = Side::Buy;
    Price   px = 0;
    Qty     open = 0;
};

// The matching core: owns the order book, agent settlement state, the price-time
// clock and the fee logic. A pure function of the (ts, seq, msg) stream it is
// fed (plus the fair it is told). No RNG, no market model, no agent polling —
// those live in the driver above it. Shared unchanged across all tiers.
class MatchCore {
public:
    explicit MatchCore(MatchConfig cfg) : cfg_(std::move(cfg)) { clamp_config(cfg_); }

    void init_agents(int n) {
        agents_.assign(static_cast<std::size_t>(n), AgentState{});
        limit_.assign(static_cast<std::size_t>(n), cfg_.position_limit);
        for (std::size_t a = 0; a < limit_.size() && a < cfg_.seat_limits.size(); ++a)
            if (cfg_.seat_limits[a] > 0) limit_[a] = clamp_i(cfg_.seat_limits[a], 0, kMaxPositionLimit);
    }
    void set_fair(Price f) { cur_fair_ = f; }         // current fair, for maker metrics

    // Everyone starts with the match's position limit. A driver may give one of
    // its own house bots a different one (Agent::position_limit); players never.
    void set_position_limit(AgentId a, Qty limit) {
        limit_[static_cast<std::size_t>(a)] = clamp_i(limit, 0, kMaxPositionLimit);
    }
    Qty position_limit(AgentId a) const { return limit_[static_cast<std::size_t>(a)]; }

    // Apply one sequenced message, appending any resulting trades/rejects.
    // stp_cancels (optional) receives the ids of the caller's own resting
    // orders dropped by self-trade prevention — L0/L1 agents see own_orders
    // every tick and self-heal, but an L2a participant tracks its book via
    // acks and must be TOLD (its order vanished with no fill and no cancel).
    // changes (optional) receives every resting order the message touched, in
    // the order it happened: the L2 feed publishes the book from it. Asking
    // for either list changes nothing about what the message does.
    void apply(const SeqMsg& m,
               std::vector<Trade>& trades, std::vector<RejectRecord>& rejects,
               std::vector<OrderId>* stp_cancels = nullptr,
               std::vector<BookChange>* changes = nullptr);

    // White-box accessors for the driver / tests / tooling.
    const AgentState& state(AgentId a) const { return agents_[static_cast<std::size_t>(a)]; }
    const OrderBook&  book() const { return book_; }
    std::int64_t      total_volume() const { return total_volume_; }
    OrderId           next_oid() const { return next_oid_; }  // advanced <=> an id was assigned

private:
    bool passes_limit(AgentId a, Side side, Qty qty) const;
    void submit(AgentId a, const NewOrder& no,
                std::vector<Trade>& trades, std::vector<RejectRecord>& rejects,
                std::vector<OrderId>* stp_cancels, std::vector<BookChange>* changes);
    void do_cancel(AgentId a, OrderId id, std::vector<BookChange>* changes);
    void apply_fill(AgentId buyer, AgentId seller, Price px, Qty qty,
                    AgentId taker, AgentId maker);
    void inc_exposure(AgentId a, Side s, Qty q);
    void dec_exposure(AgentId a, Side s, Qty q);

    MatchConfig             cfg_;
    std::vector<AgentState> agents_;
    std::vector<Qty>        limit_;         // per-agent position limit
    OrderBook               book_;
    OrderId                 next_oid_ = 1;
    Seq                     clock_ = 1;     // total event order (price-time priority + trades)
    Seq                     trade_count_ = 0;   // trades so far: Trade::number
    Price                   cur_fair_ = 0;  // current fair (for maker metrics)
    std::int64_t            total_volume_ = 0;
};

} // namespace tp
