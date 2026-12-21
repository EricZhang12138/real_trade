#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "tp/agent.hpp"
#include "tp/broadcast_log.hpp"
#include "tp/clock.hpp"
#include "tp/config.hpp"
#include "tp/l2a_wire.hpp"
#include "tp/market.hpp"
#include "tp/match_core.hpp"
#include "tp/shm.hpp"
#include "tp/spsc_ring.hpp"

namespace tp {

class MatchLog; // defined in tp/log.hpp

// Real-time knobs for L2a. Market model, risk limits and fees still come from
// MatchConfig; this governs timing, transport sizing and shm naming. The
// config is the shared contract: participants compute region names and sizes
// from the same values the sequencer used to create them.
struct L2aConfig {
    std::int64_t tick_interval_ns = 1'000'000;  // real wall-clock between market ticks
    std::int64_t num_ticks = 1'000;             // match length in ticks
    std::int64_t drain_ns = 5'000'000;          // grace after the last tick for in-flight orders
    std::size_t  order_ring_cap = 1'024;        // per-participant inbound ring (slots)
    std::size_t  ack_ring_cap = 4'096;          // per-participant private ack ring (slots)
    std::size_t  md_capacity = 1u << 20;        // broadcast log slots for the whole match
    std::string  shm_prefix = "/tp_l2a";        // regions: <prefix>_md, <prefix>_p<i>

    std::string md_name() const { return shm_prefix + "_md"; }
    std::string participant_name(int i) const { return shm_prefix + "_p" + std::to_string(i); }
};

// The recorded match: every market tick (with the fair the seeded market
// produced at that wall-clock moment) and every sequenced inbound message,
// in authoritative (ts, seq) order. Real timing cannot be regenerated from a
// seed, so THIS is what reproduces an L2a match (tiers design section 8):
// l2a_replay() feeds it back through a fresh MatchCore and must re-produce a
// bit-identical tape hash.
struct L2aTapeEvent {
    bool         is_tick = false;
    std::int64_t ts = 0;
    Price        fair = 0;  // tick only
    SeqMsg       msg{};     // apply only
};
struct L2aTape {
    std::vector<L2aTapeEvent> events;
};

// Tier L2a driver: real wall-clock, busy-polling sequencer. The third sibling
// on the MatchCore seam — same core, book, market model and tape as L0/L1;
// what changes is the clock (HwClock at ring-pull time) and the transport
// (shm rings in, shm broadcast out). Single-threaded; the caller pins it.
//
// The sequencer never blocks on a participant: full ack rings drop acks, the
// broadcast log never waits for readers, and an idle ring just costs one
// cache-line peek per sweep. Sweep order is drawn per pass (random start and
// direction) so same-sweep arrivals resolve pairwise 50/50 — plain rotation
// does not (see run()).
class L2aEngine {
public:
    // Creates the shm regions; participants may attach as soon as this
    // returns. The engine is the owner — regions unlink when it destructs.
    L2aEngine(MatchConfig cfg, L2aConfig l2, std::vector<std::string> names);

    bool valid() const { return valid_; }  // shm creation succeeded

    // MD events dropped because the broadcast log filled (its last slot is
    // reserved for End-of-match, which is therefore always delivered). Any
    // nonzero value means md_capacity was undersized for the match.
    std::uint64_t md_dropped() const { return md_dropped_; }

    // Run the match in real time. Records the canonical log (hashable tape)
    // into `log` and the replayable event stream into `tape`, if given.
    MatchResult run(MatchLog* log = nullptr, L2aTape* tape = nullptr);

    // White-box for tests / tooling.
    const std::vector<Price>& fair_trace() const { return fair_trace_; }
    const OrderBook&          book() const { return core_.book(); }
    const AgentState&         state(AgentId a) const { return core_.state(a); }

private:
    void emit_tick(MatchLog* log, L2aTape* tape, std::int64_t now);
    void apply_msg(MatchLog* log, L2aTape* tape, int a, const OrderWire& w);
    void push_md(const MdWire& m);   // reserves the final slot for End
    MatchResult finish(MatchLog* log, Price final_fair);

    MatchConfig cfg_;
    L2aConfig   l2_;
    std::vector<std::string> names_;
    int         n_ = 0;
    MatchCore   core_;
    Market      market_;
    HwClock     clk_;

    ShmRegion                md_region_;
    std::vector<ShmRegion>   p_regions_;
    BroadcastLog<MdWire>     md_;
    std::vector<SpscRing<OrderWire>> in_;   // consumer side
    std::vector<SpscRing<AckWire>>   ack_;  // producer side
    bool valid_ = false;

    Seq                 next_seq_ = 1;
    std::uint64_t       md_dropped_ = 0;
    std::vector<Price>  fair_trace_;
    std::vector<Trade>        trades_;   // scratch, kept warm across applies
    std::vector<RejectRecord> rejects_;
    std::vector<OrderId>      stp_;      // scratch: STP-dropped resting orders
};

// Participant-side transport: attach to the regions the sequencer created,
// poll the feed and private acks, send orders. The D4 SDK wraps this; tests
// use it directly. Cheap value type; one per participant process/thread.
class L2aClient {
public:
    static L2aClient connect(const L2aConfig& l2, int participant);

    bool valid() const { return valid_; }
    bool send(const OrderWire& w) { return orders_.try_push(w); }
    bool poll_md(MdWire& out) {    // advances the feed cursor on success
        if (!md_.read(cursor_, out)) return false;
        ++cursor_;
        return true;
    }
    bool poll_ack(AckWire& out) { return acks_.try_pop(out); }

private:
    ShmRegion            md_region_;
    ShmRegion            p_region_;
    BroadcastLog<MdWire> md_;
    SpscRing<OrderWire>  orders_;  // producer side
    SpscRing<AckWire>    acks_;    // consumer side
    std::uint64_t        cursor_ = 0;
    bool valid_ = false;
};

// Re-run a recorded match through a fresh MatchCore, re-recording the
// canonical log. Deterministic: same tape -> same hash, which must equal the
// live run's hash. `names` must match the live run (they shape the result
// record).
MatchResult l2a_replay(const MatchConfig& cfg, const std::vector<std::string>& names,
                       const L2aTape& tape, MatchLog* log = nullptr);

} // namespace tp
