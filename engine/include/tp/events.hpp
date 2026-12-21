#pragma once
#include <cstdint>
#include <queue>
#include <vector>
#include "tp/match_core.hpp"

namespace tp {

// What kind of thing is due to happen at a virtual time.
enum class EvKind : std::uint8_t {
    MarketTick,   // advance the continuous fair, emit market data
    Deliver,      // wake a participant with a market-data event
    Apply,        // a participant's order/cancel reaches the matcher
    Timer,        // a timer the participant armed has fired
};

// The market-data payload a Deliver carries (why a participant woke).
enum class MdKind : std::uint8_t { Signal, Trade, BookDelta };

struct Event {
    std::int64_t ts = 0;      // virtual time, ns
    Seq          seq = 0;     // enqueue order; (ts, seq) is the total order
    EvKind       kind = EvKind::MarketTick;
    AgentId      who = -1;    // participant, for Deliver / Timer
    MdKind       md = MdKind::Signal;
    SeqMsg       msg{};       // for Apply
};

// Deterministic min-priority queue over (ts, seq). seq is assigned on push in
// strictly increasing order, so events with equal ts fire in the order they were
// enqueued; single-threaded dispatch makes that reproducible. This is the engine
// of the virtual-time tiers — the only thing that differs across L1/L2 is what
// assigns `ts` (the clock).
class EventQueue {
public:
    void push(std::int64_t ts, EvKind kind, AgentId who = -1,
              MdKind md = MdKind::Signal, SeqMsg msg = SeqMsg{}) {
        heap_.push(Event{ts, next_seq_++, kind, who, md, msg});
    }

    bool  empty() const { return heap_.empty(); }
    Event pop() { Event e = heap_.top(); heap_.pop(); return e; }
    Seq   issued() const { return next_seq_; }

private:
    struct Cmp {
        bool operator()(const Event& a, const Event& b) const {
            if (a.ts != b.ts) return a.ts > b.ts;   // smaller ts first
            return a.seq > b.seq;                    // then smaller seq
        }
    };
    std::priority_queue<Event, std::vector<Event>, Cmp> heap_;
    Seq next_seq_ = 0;
};

} // namespace tp
