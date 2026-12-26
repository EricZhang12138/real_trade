#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "tp/agent.hpp"
#include "tp/broadcast_log.hpp"
#include "tp/clock.hpp"
#include "tp/config.hpp"
#include "tp/heap_ring.hpp"
#include "tp/l2_match.hpp"
#include "tp/l2a_wire.hpp"
#include "tp/shm.hpp"
#include "tp/spsc_ring.hpp"

namespace tp {

// What a bot is handed to join a match: two handles (file descriptors) and
// nothing else (docs/l2a-fence-design.md, D-F8). The regions have no names, and
// a bot learns their sizes from the handles. Which seat it has is the engine's
// business: the handle is the seat.
struct L2aHandles {
    int feed = -1;   // the market data. It can be read, never written.
    int own = -1;    // this seat's region: the order ring it writes, the answer ring it reads
};
// The numbers a bot that is a program of its own finds them under
// (tp/l2a_launch.hpp, tp/l2a_bot_main.hpp). 5 is for our own bots only.
inline constexpr int kBotFeedFd = 3, kBotOwnFd = 4, kBotExtraFd = 5;

// Where a region's second ring starts: on a cache line of its own.
inline std::size_t l2a_align64(std::size_t x) { return (x + 63) & ~static_cast<std::size_t>(63); }

// Real-time knobs for L2a. Market model, risk limits and fees still come from
// MatchConfig; this governs timing and transport sizing. Only the engine needs
// it: a participant is handed L2aHandles.
struct L2aConfig {
    std::int64_t tick_interval_ns = 1'000'000;  // real wall-clock between market ticks
    std::int64_t num_ticks = 1'000;             // match length in ticks
    std::int64_t drain_ns = 5'000'000;          // grace after the last tick for in-flight orders
    std::size_t  order_ring_cap = 1'024;        // per-participant inbound ring (slots)
    std::size_t  ack_ring_cap = 4'096;          // per-participant private ack ring (slots)
    std::size_t  md_capacity = 1u << 20;        // broadcast log slots for the whole match
    std::size_t  stream_cap = 1u << 16;         // stamped messages waiting for the matcher (slots)
    int          watch_core = -1;               // CPU core for the watcher thread (-1 = not pinned)

    // The most messages of one participant that are read per second of the
    // engine's clock, as a steady rate: one every 1/cap of a second, with up to
    // a hundredth of a second's worth read at once. What a bot sends faster
    // than that is not refused: it waits, unread, in the bot's own ring, and
    // when that ring is full the bot's sends fail. So an excess costs the
    // engine nothing at all. (Until Dec 26, 2026 each excess message was taken,
    // queued and answered with a refusal: a bot that flooded put the whole
    // match behind. docs/l2a-league-design.md, Reviewed.) 0 = no cap.
    //
    // From data level 2 every order and cancel that is applied is on the feed,
    // and the feed is one log sized for the whole match: without a cap a single
    // bot can fill it for everyone, on purpose or by requoting on every change
    // it causes itself (docs/data-levels-design.md). With a cap, md_needed()
    // says how big the log has to be, and an engine with a smaller one is not
    // valid: it fails before the match, not in the middle of it.
    int          max_msgs_per_sec = 0;

    // Feed log slots after which the log cannot fill, or 0 if there is no cap
    // to bound it. Every tick is one record and the end one more. A message that
    // is applied puts at most three on the feed over its life at data level 2 or
    // 3 (its order resting; then that order being filled: the change to the book
    // and the trade), and at most one at level 1 (a trade).
    std::size_t md_needed(int participants, int data_level) const {
        if (max_msgs_per_sec <= 0) return 0;
        const std::int64_t ticks = num_ticks > 0 ? num_ticks : 0;
        const std::int64_t seconds = (ticks * tick_interval_ns + drain_ns) / 1'000'000'000 + 2;   // cap windows a match can touch
        const std::int64_t per_msg = data_level >= 2 ? 3 : 1;
        return static_cast<std::size_t>(ticks + 1 + per_msg * participants * max_msgs_per_sec * seconds);
    }
};

// Tier L2a driver: real wall-clock. The third sibling on the MatchCore seam —
// same core, book, market model and tape as L0/L1; what changes is the clock
// (HwClock) and the transport (shm rings in, shm broadcast out).
//
// Two threads (docs/l2a-watcher-design.md):
//   watcher — only looks at the order rings and the clock. It stamps each
//             message the moment it shows up and appends it to one ordered
//             stream. Ticks are stamped into the same stream.
//   matcher — the thread that calls run(). Takes the stream in order (L2Match):
//             applies, tapes, acks, broadcasts. However long that takes, it can no
//             longer make two orders look simultaneous.
//
// Nothing blocks on a participant: full ack rings drop acks, the broadcast log
// never waits for readers, and an idle ring costs one cache-line peek per pass.
// Nor can a participant reach the engine through the region it shares with it:
// the engine keeps every size and its own counters in its own memory, and
// checks what it reads from there (tp/spsc_ring.hpp).
// Two messages seen in the same pass (tens of ns) are a true tie; each pass
// starts at a random ring in a random direction so ties are pairwise 50/50 —
// plain rotation is not (see watch()).
class L2aEngine : private L2Sink {
public:
    // Creates the shm regions; participants may join as soon as this returns.
    L2aEngine(MatchConfig cfg, L2aConfig l2, std::vector<std::string> names);

    bool valid() const { return valid_; }  // shm creation succeeded

    // What to hand to the bot in seat `p`. The handles stay the engine's: they
    // close when it destructs. They do not pass to a program started from this
    // one unless the launcher passes them on.
    L2aHandles handles(int p) const {
        return {md_region_.handle(), p_regions_[static_cast<std::size_t>(p)].handle()};
    }

    // MD events dropped because the broadcast log filled (its last slot is
    // reserved for End-of-match, which is therefore always delivered). Any
    // nonzero value means md_capacity was undersized for the match.
    std::uint64_t md_dropped() const { return md_dropped_; }

    // Passes in which the watcher found messages in more than one ring, i.e.
    // whose relative order was a coin flip.
    std::uint64_t tied_passes() const { return tied_passes_; }
    // Times the watcher had to wait because the matcher fell stream_cap behind.
    // Nonzero means arrival stamps were delayed: raise stream_cap.
    std::uint64_t stream_stalls() const { return stream_stalls_; }
    // Messages of participant p that were still unread in its ring when the
    // match ended: it sent faster than max_msgs_per_sec lets through (or sent
    // in the last moment). By the bot's own word, so only good for telling the
    // bot's owner. Read after run().
    std::uint64_t left_waiting(int p) const { return in_[static_cast<std::size_t>(p)].waiting(); }
    // Times a counter in participant p's region could not be true: it wrote
    // where only the ring's own code should. Read after run().
    std::uint64_t ring_faults(int p) const {
        return in_[static_cast<std::size_t>(p)].faults() + ack_[static_cast<std::size_t>(p)].faults();
    }

    // A bot says hello when it has joined (L2aClient::connect does). This waits
    // until every seat has, or `timeout_ns` has passed, and returns how many
    // have. A bot that is a program of its own takes a moment to start, and a
    // match that began without it would hand it ticks that are already over.
    // A seat that never says hello delays the start by the timeout and no more.
    // Call it before run(), or not at all.
    int wait_joined(std::int64_t timeout_ns);
    bool joined(int p) const { return joined_[static_cast<std::size_t>(p)]; }

    // Run the match in real time, on the calling thread plus the watcher thread
    // it starts. Records the canonical log (hashable tape)
    // into `log` and the replayable event stream into `tape`, if given.
    MatchResult run(MatchLog* log = nullptr, L2aTape* tape = nullptr);

    // White-box for tests / tooling.
    const std::vector<Price>& fair_trace() const { return match_.fair_trace(); }
    const OrderBook&          book() const { return match_.core().book(); }
    const AgentState&         state(AgentId a) const { return match_.core().state(a); }

private:
    void watch(SpscRing<Arrival> out, std::int64_t t0);   // the watcher thread
    void ack(AgentId to, const AckWire& k) override;
    void md(const MdWire& m) override;   // reserves the final slot for End

    L2aConfig   l2_;
    int         n_ = 0;
    int         level_ = 2;   // the match's data level (before match_: it is read from the config match_ takes)
    L2Match     match_;
    HwClock     clk_;

    ShmRegion                md_region_;
    std::vector<ShmRegion>   p_regions_;
    BroadcastLog<MdWire>     md_;
    std::vector<SpscRing<OrderWire>> in_;   // consumer side
    std::vector<SpscRing<AckWire>>   ack_;  // producer side
    bool valid_ = false;

    std::uint64_t       md_dropped_ = 0;
    std::uint64_t       tied_passes_ = 0;    // watcher's; read after run()
    std::uint64_t       stream_stalls_ = 0;  // watcher's; read after run()
    std::vector<bool>          joined_;      // wait_joined()'s
};

// Participant-side transport: map the two regions it was handed, poll the feed
// and private acks, send orders. The D4 SDK wraps this; tests use it directly.
// One per participant process/thread.
class L2aClient {
public:
    static L2aClient connect(L2aHandles h);

    bool valid() const { return valid_; }
    bool send(const OrderWire& w) { return orders_.try_push(w); }
    bool poll_md(MdWire& out) {    // advances the feed cursor on success
        if (!md_.read(cursor_, out)) return false;
        ++cursor_;
        return true;
    }
    bool poll_ack(AckWire& out) { return acks_.try_pop(out); }
    bool closed() const { return false; }   // shared memory has no connection to lose

private:
    ShmRegion            md_region_;
    ShmRegion            p_region_;
    BroadcastLog<MdWire> md_;
    SpscRing<OrderWire>  orders_;  // producer side
    SpscRing<AckWire>    acks_;    // consumer side
    std::uint64_t        cursor_ = 0;
    bool valid_ = false;
};

// In the header: a bot's program is built from the headers alone, with no
// library of ours to link (tools/l2a_host.py).
// Everything a participant needs to know is in the two regions: how big they
// are (from the handles), and how big each ring and the log is (from their
// headers, which the engine wrote and which are checked against those sizes).
inline L2aClient L2aClient::connect(L2aHandles h) {
    L2aClient c;
    c.md_region_ = ShmRegion::map(h.feed, /*writable=*/false);
    c.p_region_ = ShmRegion::map(h.own, /*writable=*/true);
    if (!c.md_region_.valid() || !c.p_region_.valid()) return c;
    c.md_ = BroadcastLog<MdWire>::attach(c.md_region_.data(), c.md_region_.size());
    c.orders_ = SpscRing<OrderWire>::attach(c.p_region_.data(), c.p_region_.size());
    if (!c.md_.valid() || !c.orders_.valid()) return c;
    const std::size_t ord_bytes = l2a_align64(SpscRing<OrderWire>::bytes_for(c.orders_.capacity()));
    if (ord_bytes >= c.p_region_.size()) return c;
    c.acks_ = SpscRing<AckWire>::attach(static_cast<char*>(c.p_region_.data()) + ord_bytes,
                                        c.p_region_.size() - ord_bytes);
    c.valid_ = c.acks_.valid();
    if (c.valid_) c.orders_.try_push(OrderWire::hello());
    return c;
}

} // namespace tp
