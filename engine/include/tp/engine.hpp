#pragma once
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>
#include "tp/agent.hpp"
#include "tp/config.hpp"
#include "tp/id_mask.hpp"
#include "tp/market.hpp"
#include "tp/match_core.hpp"
#include "tp/rng.hpp"

namespace tp {

class MatchLog;           // defined in tp/log.hpp

// L0 driver: advances the (hidden) market, polls agents in a lock-step
// round, shuffles their actions for fair cross-agent priority, then feeds the
// resulting (ts, seq, msg) stream to the shared MatchCore and settles.
// Single-threaded; every source of nondeterminism is a named seeded sub-stream.
class Engine {
public:
    Engine(MatchConfig cfg,
           std::vector<std::unique_ptr<Agent>> agents,
           std::vector<std::string> names);

    MatchResult run(MatchLog* log = nullptr);

    // White-box accessors for tests / tooling.
    Price              current_fair() const { return market_.fair(); }
    const AgentState&  state(AgentId a) const { return core_.state(a); }
    const OrderBook&   book() const { return core_.book(); }
    const MatchConfig& config() const { return cfg_; }

private:
    void step_once(std::int64_t step, MatchLog* log);

    MatchConfig                         cfg_;
    std::vector<std::unique_ptr<Agent>> bots_;
    std::vector<std::string>            names_;
    MatchCore                           core_;          // shared matching core
    std::vector<Rng>                    streams_;       // agent:<id>
    Rng                                 shuffle_rng_;   // match:shuffle
    Market                              market_;        // market stream
    IdMask                              ids_;           // order ids as the agents are shown them
    std::deque<std::vector<Trade>>      recent_;        // last recent_trades_k steps
};

} // namespace tp
