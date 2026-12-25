#pragma once
#include <climits>
#include <cstdint>
#include <string>
#include <vector>
#include "tp/agent.hpp"
#include "tp/config.hpp"
#include "tp/id_mask.hpp"
#include "tp/l2a_wire.hpp"
#include "tp/market.hpp"
#include "tp/match_core.hpp"
#include "tp/spsc_ring.hpp"

namespace tp {

class MatchLog; // defined in tp/log.hpp

// One entry of the single ordered stream. Whoever fills the stream (L2a: the
// watcher over shared memory, L2b: the receiver over the network) has already
// decided the order; everything after it just follows.
struct alignas(64) Arrival {
    enum class Kind : std::int32_t {
        Order,    // apply to the match core
        Refuse,   // refused at the door (L2b rate limit): answer, but never apply or tape
        Tick,     // move the hidden fair price, publish the top of the book (at every data level)
        End,
    };
    Kind         kind = Kind::Order;
    std::int32_t agent = 0;   // Order / Refuse
    std::int64_t ts = 0;      // the authoritative stamp
    OrderWire    w{};         // Order / Refuse
};

// The recorded match: every market tick (with the fair the seeded market
// produced at that wall-clock moment) and every sequenced inbound message,
// in authoritative (ts, seq) order. Real timing cannot be regenerated from a
// seed, so THIS is what reproduces an L2 match (tiers design section 8):
// l2a_replay() feeds it back through a fresh MatchCore and must re-produce a
// bit-identical tape hash.
struct L2aTapeEvent {
    bool         is_tick = false;
    std::int64_t ts = 0;
    Price        fair = 0;  // tick only. On the tape, never on the feed.
    SeqMsg       msg{};     // apply only
    std::uint64_t tag = 0;  // apply only: the sender's OrderWire.tag. Tooling only, never hashed.
};
struct L2aTape {
    std::vector<L2aTapeEvent> events;
};

// Where the match sends its news. L2a: shared memory. L2b: the network.
class L2Sink {
public:
    virtual ~L2Sink() = default;
    virtual void ack(AgentId to, const AckWire& k) = 0;  // private
    virtual void md(const MdWire& m) = 0;                // public; the last one is End
};

// When the next tick is due, and when the match is over.
class TickTimer {
public:
    TickTimer(std::int64_t t0, std::int64_t interval, std::int64_t ticks, std::int64_t drain)
        : interval_(interval), left_(ticks), drain_(drain), next_(t0 + interval),
          // <= 0: a negative tick count must not mean "run forever with no End".
          end_(ticks <= 0 ? t0 + drain : INT64_MAX) {}
    bool due(std::int64_t now) {            // true once per owed tick
        if (left_ <= 0 || now < next_) return false;
        next_ += interval_;
        if (--left_ == 0) end_ = now + drain_;
        return true;
    }
    bool over(std::int64_t now) const { return now >= end_; }

private:
    std::int64_t interval_, left_, drain_, next_, end_;
};

// The second half of both L2 engines: takes the ordered stream one entry at a
// time, applies it to the shared match core, tapes it, and reports the results.
class L2Match {
public:
    L2Match(MatchConfig cfg, std::vector<std::string> names, L2Sink& sink);

    // Runs until the stream's End. `yield_idle` gives the CPU away while there
    // is nothing to do (for hosts without a core to spare for this thread).
    MatchResult run(SpscRing<Arrival> stream, MatchLog* log, L2aTape* tape, bool yield_idle);
    MatchResult result(MatchLog* log) const;

    const MatchCore&          core() const { return core_; }
    const std::vector<Price>& fair_trace() const { return fair_trace_; }

private:
    void tick(MatchLog* log, L2aTape* tape, std::int64_t ts);
    void order(MatchLog* log, L2aTape* tape, int a, const OrderWire& w, std::int64_t ts);
    void publish_book(std::int64_t ts);

    std::vector<std::string> names_;
    L2Sink&   sink_;
    int       level_;   // the match's data level: what of the book goes on the feed
    IdMask    ids_;     // order ids as they leave: in answers and on the feed. The core and the tape keep the real ones.
    MatchCore core_;
    Market    market_;
    Seq       next_seq_ = 1;
    std::vector<Price>        fair_trace_;
    std::vector<Trade>        trades_;   // scratch, kept warm across applies
    std::vector<RejectRecord> rejects_;
    std::vector<OrderId>      stp_;      // scratch: STP-dropped resting orders
    std::vector<BookChange>   changes_;  // scratch: the resting orders one message touched
};

// Re-run a recorded match through a fresh MatchCore, re-recording the
// canonical log. Deterministic: same tape -> same hash, which must equal the
// live run's hash. `names` must match the live run (they shape the result
// record). Works for L2a and L2b tapes alike.
MatchResult l2a_replay(const MatchConfig& cfg, const std::vector<std::string>& names,
                       const L2aTape& tape, MatchLog* log = nullptr);

} // namespace tp
