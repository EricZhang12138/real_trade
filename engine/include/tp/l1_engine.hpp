#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "tp/agent.hpp"
#include "tp/config.hpp"
#include "tp/events.hpp"
#include "tp/market.hpp"
#include "tp/match_core.hpp"
#include "tp/rng.hpp"

namespace tp {

// Virtual-time knobs for L1 (all in ns). The market model, risk limits and fees
// still come from MatchConfig; this only governs *timing*.
struct L1Config {
    std::int64_t tick_interval_ns = 1'000'000;        // virtual time between market ticks (1 ms)
    std::int64_t feed_latency_ns  = 0;                // MD delivery latency (equal for all in L1)
    std::int64_t default_compute_latency_ns = 1'000;  // declared per-participant reaction cost (1 us)
};

class MatchLog;           // defined in tp/log.hpp

// Tier L1 driver: event-driven, virtual-time. Same MatchCore + market + tape as
// the L0 Engine; the lock-step round + shuffle are replaced by a (ts, seq) event
// queue, and arrival time (not a seed shuffle) breaks priority ties. Single-
// threaded and seed-reproducible.
//
// B1 scope: the discrete-event skeleton — a MarketTick loop driving the
// continuous fair. Participants / matching are wired in B2.
class L1Engine {
public:
    L1Engine(MatchConfig cfg, L1Config l1,
             std::vector<std::unique_ptr<Agent>> agents,
             std::vector<std::string> names);

    MatchResult run(MatchLog* log = nullptr);

    // White-box for tests: the fair value emitted at each MarketTick, in order.
    const std::vector<Price>& fair_trace() const { return fair_trace_; }

private:
    MatchConfig                         cfg_;
    L1Config                            l1_;
    std::vector<std::unique_ptr<Agent>> bots_;
    std::vector<std::string>            names_;
    MatchCore                           core_;
    Market                              market_;
    EventQueue                          q_;
    std::int64_t                        now_ = 0;
    std::vector<Price>                  fair_trace_;
};

} // namespace tp
