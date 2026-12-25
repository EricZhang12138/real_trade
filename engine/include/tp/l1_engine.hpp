#pragma once
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>
#include "tp/agent.hpp"
#include "tp/config.hpp"
#include "tp/events.hpp"
#include "tp/id_mask.hpp"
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
    int          max_wakes_per_tick = 64;             // per participant; later events wait for the next tick
};

class MatchLog;           // defined in tp/log.hpp

// Tier L1 driver: event-driven, virtual-time. Same MatchCore + market + tape as
// the L0 Engine; the lock-step round + shuffle are replaced by a (ts, seq) event
// queue, and arrival time (not a seed shuffle) breaks priority ties. Single-
// threaded and seed-reproducible.
//
// Each MarketTick advances the hidden fair and wakes every participant with
// the fresh book and trades; the orders a participant emits are scheduled to reach
// the matcher at wake_ts + feed_latency + its compute latency. A faster
// participant's orders therefore arrive first and win queue priority / pick-offs.
//
// Between ticks, participants that opted in (Agent::wake_mask) are also woken by
// trades and by their own fills/rejects (docs/l1-event-wakeups-design.md). A
// participant does one thing at a time: until its compute latency has elapsed it
// is busy, and whatever happens meanwhile reaches it as one batch afterwards.
class L1Engine {
public:
    L1Engine(MatchConfig cfg, L1Config l1,
             std::vector<std::unique_ptr<Agent>> agents,
             std::vector<std::string> names);

    MatchResult run(MatchLog* log = nullptr);

    // Declared reaction latency for one participant (the Phase-B knob; Phase C
    // replaces it with metered compute). Lower = reacts sooner. Clamped to
    // >= 0: a negative value would schedule arrivals in the past and jump the
    // whole queue.
    void set_latency(AgentId a, std::int64_t ns) {
        latency_[static_cast<std::size_t>(a)] = ns < 0 ? 0 : ns;
    }

    // White-box for tests: the fair value emitted at each MarketTick, in order.
    const std::vector<Price>& fair_trace() const { return fair_trace_; }
    const OrderBook&          book() const { return core_.book(); }
    const AgentState&         state(AgentId a) const { return core_.state(a); }
    const MatchConfig&        config() const { return cfg_; }

private:
    void on_tick(MatchLog* log);
    void on_apply(const Event& e, MatchLog* log);
    void on_deliver(AgentId a);

    Observation make_obs(AgentId a, const BookSnapshot& snap,
                         const std::vector<Trade>& recent) const;
    BookSnapshot shown_book() const;                        // the book at the match's data level, ids scrambled
    std::vector<Trade> recent_trades() const;
    bool busy(AgentId a) const;
    void run_tick(AgentId a, const Observation& obs);
    void send(AgentId a, const Action& act);                // schedule its orders, mark it busy
    void queue_deliver(AgentId a);                          // run `a` as soon as it is free
    void shuffle(std::vector<AgentId>& who, Rng& rng);

    MatchConfig                         cfg_;
    L1Config                            l1_;
    std::vector<std::unique_ptr<Agent>> bots_;
    std::vector<std::string>            names_;
    MatchCore                           core_;
    Market                              market_;
    IdMask                              ids_;            // order ids as the agents are shown them
    EventQueue                          q_;
    std::vector<Rng>                    streams_;        // agent:<id>
    Rng                                 wake_rng_;       // l1:wake (per-tick wake shuffle)
    Rng                                 deliver_rng_;    // l1:deliver (order among agents woken together)
    std::vector<Rng>                    arrival_rng_;    // l1:arrival:<id> (random_arrival agents)
    std::vector<std::int64_t>           latency_;        // per-agent compute latency (ns)

    struct WakeState {
        unsigned     mask = 0;            // WakeKinds it opted in to
        Wake         pending;             // happened, not yet handled
        std::int64_t busy_until = 0;      // when its current handler finishes
        bool         queued = false;      // a Deliver for it is in the queue
        bool         missed_tick = false; // a tick arrived while it was busy
        int          wakes = 0;           // wake-ups so far this tick
    };
    std::vector<WakeState>              wake_;
    std::deque<std::vector<Trade>>      recent_;         // trades over the last recent_trades_k ticks
    std::vector<Trade>                  cur_trades_;     // trades since the last tick roll
    std::int64_t                        now_ = 0;        // current virtual time
    std::int64_t                        tick_index_ = -1;       // current tick, 0-based (-1 before the first)
    std::vector<Price>                  fair_trace_;
};

} // namespace tp
