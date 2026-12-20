#pragma once
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>
#include "tp/agent.hpp"
#include "tp/book.hpp"
#include "tp/config.hpp"
#include "tp/market.hpp"
#include "tp/rng.hpp"

namespace tp {

struct AgentState {
    Qty  position = 0;
    Cash cash = 0;
    Qty  open_buy = 0;        // resting buy-side exposure
    Qty  open_sell = 0;       // resting sell-side exposure
    Qty  maker_volume = 0;    // qty filled as the maker (liquidity provided)
    Cash spread_earned = 0;   // maker edge vs. the step's fair, summed
};

class MatchLog;           // defined in tp/log.hpp

// Drives a match: steps the market, polls agents, shuffles cross-agent order,
// matches, settles. Single-threaded; every source of nondeterminism is a named
// seeded sub-stream.
class Engine {
public:
    Engine(MatchConfig cfg,
           std::vector<std::unique_ptr<Agent>> agents,
           std::vector<std::string> names);

    MatchResult run(MatchLog* log = nullptr);

    // White-box accessors for tests / tooling.
    Price              current_fair() const { return market_.fair(); }
    const AgentState&  state(AgentId a) const { return agents_[static_cast<std::size_t>(a)]; }
    const OrderBook&   book() const { return book_; }
    const MatchConfig& config() const { return cfg_; }

private:
    void step_once(std::int64_t step, MatchLog* log);
    bool passes_limit(AgentId a, Side side, Qty qty) const;
    void submit(AgentId a, const NewOrder& no,
                std::vector<Trade>& trades, std::vector<RejectRecord>& rejects);
    void do_cancel(AgentId a, OrderId id);
    void apply_fill(AgentId buyer, AgentId seller, Price px, Qty qty,
                    AgentId taker, AgentId maker);
    void inc_exposure(AgentId a, Side s, Qty q);
    void dec_exposure(AgentId a, Side s, Qty q);

    MatchConfig                         cfg_;
    std::vector<std::unique_ptr<Agent>> bots_;
    std::vector<std::string>            names_;
    std::vector<AgentState>             agents_;
    std::vector<Rng>                    streams_;       // agent:<id>
    std::vector<Rng>                    signal_rng_;    // signal:<id>
    Rng                                 shuffle_rng_;   // match:shuffle
    Market                              market_;        // market stream
    OrderBook                           book_;
    OrderId                             next_oid_ = 1;
    Seq                                 clock_ = 1;     // total event order (priority + trades)
    Price                               cur_fair_ = 0;  // this step's fair (for maker metrics)
    std::int64_t                        total_volume_ = 0;
    std::deque<std::vector<Trade>>      recent_;        // last recent_trades_k steps
};

} // namespace tp
