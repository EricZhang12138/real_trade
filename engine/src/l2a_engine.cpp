#include "tp/l2a_engine.hpp"
#include "tp/log.hpp"
#include "tp/pin.hpp"
#include "tp/rng.hpp"
#include <algorithm>
#include <climits>
#include <cstring>
#include <memory>
#include <new>
#include <thread>
#include <utility>

namespace tp {

namespace {

std::size_t align64(std::size_t x) { return (x + 63) & ~static_cast<std::size_t>(63); }

// Shared by the live finish and the replay: the result is a pure function of
// the core's final state + the final fair, so both paths must build it the
// same way (and record it the same way) for the tape hashes to line up.
MatchResult build_result(const MatchCore& core, const std::vector<std::string>& names,
                         Price final_fair, MatchLog* log) {
    const int n = static_cast<int>(names.size());
    MatchResult res;
    res.final_fair = final_fair;
    res.total_volume = core.total_volume();
    res.outcomes.resize(static_cast<std::size_t>(n));
    for (int a = 0; a < n; ++a) {
        const AgentState& st = core.state(a);
        AgentOutcome o;
        o.id = a;
        o.name = names[static_cast<std::size_t>(a)];
        o.position = st.position;
        o.cash = st.cash;
        o.pnl = st.cash + st.position * final_fair;
        o.maker_volume = st.maker_volume;
        o.spread_earned = st.spread_earned;
        res.outcomes[static_cast<std::size_t>(a)] = o;
    }
    std::sort(res.outcomes.begin(), res.outcomes.end(),
              [](const AgentOutcome& x, const AgentOutcome& y) {
                  if (x.pnl != y.pnl) return x.pnl > y.pnl;
                  return x.id < y.id;
              });
    for (int i = 0; i < n; ++i) res.outcomes[static_cast<std::size_t>(i)].rank = i + 1;
    if (log) { log->record_result(res); res.log_hash = log->hash(); }
    return res;
}

} // namespace

L2aEngine::L2aEngine(MatchConfig cfg, L2aConfig l2, std::vector<std::string> names)
    : cfg_(std::move(cfg)),
      l2_(std::move(l2)),
      names_(std::move(names)),
      n_(static_cast<int>(names_.size())),
      core_(cfg_),
      market_(cfg_, make_stream(cfg_.seed, "market")) {
    core_.init_agents(n_);

    md_region_ = ShmRegion::create(l2_.md_name().c_str(),
                                   BroadcastLog<MdWire>::bytes_for(l2_.md_capacity));
    if (!md_region_.valid()) return;
    md_ = BroadcastLog<MdWire>::create(md_region_.data(), l2_.md_capacity);

    const std::size_t ord_bytes = align64(SpscRing<OrderWire>::bytes_for(l2_.order_ring_cap));
    const std::size_t ack_bytes = align64(SpscRing<AckWire>::bytes_for(l2_.ack_ring_cap));
    for (int i = 0; i < n_; ++i) {
        ShmRegion r = ShmRegion::create(l2_.participant_name(i).c_str(), ord_bytes + ack_bytes);
        if (!r.valid()) return;
        in_.push_back(SpscRing<OrderWire>::create(r.data(), l2_.order_ring_cap));
        ack_.push_back(SpscRing<AckWire>::create(static_cast<char*>(r.data()) + ord_bytes,
                                                 l2_.ack_ring_cap));
        if (!in_.back().valid() || !ack_.back().valid()) return; // bad ring capacity
        p_regions_.push_back(std::move(r));
    }
    if (l2_.stream_cap < 2 || (l2_.stream_cap & (l2_.stream_cap - 1)) != 0) return; // must be a power of two
    // Every tick broadcasts one MD event and the final slot is reserved for
    // End — an md_capacity that cannot even hold the ticks is a config error.
    if (static_cast<std::int64_t>(l2_.md_capacity) < l2_.num_ticks + 1) return;
    valid_ = true;
}

// Reserve the last slot for End-of-match: if the log fills mid-match the feed
// degrades (md_dropped_ counts it, the tape is unaffected), but End always
// lands — otherwise every participant would busy-spin forever waiting for it.
void L2aEngine::push_md(const MdWire& m) {
    if (md_.size() + 1 < md_.capacity()) {
        md_.push(m);
    } else {
        ++md_dropped_;
    }
}

// A market tick: advance the seeded fair, broadcast it (with the best levels)
// to everyone at once, then record. Broadcast first — the feed should not wait
// for string building.
void L2aEngine::emit_tick(MatchLog* log, L2aTape* tape, std::int64_t now) {
    const Price fair = market_.advance();
    core_.set_fair(fair);
    fair_trace_.push_back(fair);

    const BookSnapshot snap = core_.book().snapshot();
    Price bpx = 0, apx = 0;
    Qty bq = 0, aq = 0;
    if (!snap.bids.empty()) { bpx = snap.bids[0].px; bq = snap.bids[0].qty; }
    if (!snap.asks.empty()) { apx = snap.asks[0].px; aq = snap.asks[0].qty; }
    push_md(MdWire::tick(now, fair, bpx, bq, apx, aq));

    if (log) log->record_l2a_tick(now, fair, snap);
    if (tape) {
        L2aTapeEvent e;
        e.is_tick = true;
        e.ts = now;
        e.fair = fair;
        tape->events.push_back(e);
    }
}

// One message off the stream, already stamped by the watcher: apply, tape, then
// ack privately and print any trades publicly. Gateway-invalid messages are
// rejected before the core and never enter the tape.
void L2aEngine::apply_msg(MatchLog* log, L2aTape* tape, int a, const OrderWire& w, std::int64_t ts) {
    const auto ai = static_cast<std::size_t>(a);

    const bool is_cancel = w.kind == 1;
    bool ok = w.kind == 0 || w.kind == 1;
    if (!is_cancel)
        ok = ok && w.qty > 0 && (w.side == 0 || w.side == 1) && (w.type == 0 || w.type == 1);
    if (!ok) {
        AckWire k;
        k.kind = 1; k.reason = 2; k.ts = ts; k.tag = w.tag; k.px = w.px; k.qty = w.qty;
        ack_[ai].try_push(k);
        return;
    }

    SeqMsg m;
    m.ts = ts;
    m.seq = next_seq_++;
    m.agent = a;
    if (is_cancel) {
        m.is_cancel = true;
        m.cancel_id = w.cancel_id;
    } else {
        m.order.side = static_cast<Side>(w.side);
        m.order.type = static_cast<OrderType>(w.type);
        m.order.px = w.px;
        m.order.qty = w.qty;
    }

    const OrderId oid_before = core_.next_oid();
    trades_.clear();
    rejects_.clear();
    stp_.clear();
    core_.apply(m, trades_, rejects_, &stp_);
    if (log) log->record_l2a_apply(m, trades_, rejects_);
    if (tape) {
        L2aTapeEvent e;
        e.ts = ts;
        e.msg = m;
        e.tag = w.tag;
        tape->events.push_back(e);
    }

    if (!is_cancel) {
        if (!rejects_.empty()) {
            AckWire k;
            k.kind = 1; k.reason = rejects_[0].reason; k.ts = ts; k.tag = w.tag;
            k.px = w.px; k.qty = w.qty;
            ack_[ai].try_push(k);
        } else if (core_.next_oid() != oid_before) {
            AckWire k;
            k.kind = 0; k.ts = ts; k.oid = oid_before; k.tag = w.tag;
            k.px = w.px; k.qty = w.qty;
            ack_[ai].try_push(k);
        }
    }
    // Self-trade prevention silently removed these resting orders of OURS —
    // tell the participant (kind 3), or its book tracking desyncs for good.
    for (const OrderId dropped : stp_) {
        AckWire k;
        k.kind = 3; k.ts = ts; k.oid = dropped;
        ack_[ai].try_push(k);
    }
    for (const Trade& t : trades_) {
        const Side taker_side = (t.buyer == a) ? Side::Buy : Side::Sell;
        push_md(MdWire::trade(ts, t.px, t.qty, taker_side));

        AckWire tf; // taker (the applied agent)
        tf.kind = 2; tf.ts = ts; tf.oid = t.taker; tf.px = t.px; tf.qty = t.qty;
        tf.side = static_cast<std::int32_t>(taker_side);
        ack_[ai].try_push(tf);

        const AgentId mk = (t.buyer == a) ? t.seller : t.buyer; // maker side
        AckWire mf;
        mf.kind = 2; mf.ts = ts; mf.oid = t.maker; mf.px = t.px; mf.qty = t.qty;
        mf.side = static_cast<std::int32_t>(opposite(taker_side));
        ack_[static_cast<std::size_t>(mk)].try_push(mf);
    }
}

// The watcher: the one place arrival order is decided. It does nothing but peek
// at the rings, read the clock and append to the stream, so a pass stays short
// no matter how busy the matcher is.
void L2aEngine::watch(SpscRing<Arrival> out, std::int64_t t0) {
    if (l2_.watch_core >= 0) pin_this_thread(l2_.watch_core);
    const auto put = [&](const Arrival& x) {
        if (out.try_push(x)) return;
        ++stream_stalls_;
        while (!out.try_push(x)) {}
    };
    std::int64_t next_tick = t0 + l2_.tick_interval_ns;
    std::int64_t ticks_done = 0;
    // <= 0: a negative num_ticks must not mean "run forever with no End".
    std::int64_t end_ns = (l2_.num_ticks <= 0) ? t0 + l2_.drain_ns : INT64_MAX;
    Arrival x;
    // Tie arbitration. Plain rotation is NOT pairwise fair: with n rings, ring i
    // precedes ring j in (n-(j-i)) of the n phases, so when two messages are
    // present in the same pass, the lower index wins 2:1 at n=3 — measured
    // exactly that on the nano. A uniform random start AND direction makes every
    // pair's precedence (n-(j-i))/n forward and (j-i)/n backward: exactly 1/2 on
    // average. xorshift64 seeded off the clock; this arbitration is live-only
    // (the tape records the resulting order, replay never re-draws it).
    std::uint64_t arb = static_cast<std::uint64_t>(t0) | 1u;

    while (true) {
        const std::int64_t now = clk_.now_ns();
        if (ticks_done < l2_.num_ticks && now >= next_tick) {
            x.kind = Arrival::Kind::Tick;
            x.ts = now;
            put(x);
            next_tick += l2_.tick_interval_ns;
            if (++ticks_done == l2_.num_ticks) end_ns = now + l2_.drain_ns;
            continue; // catch up owed ticks before the next pass
        }
        if (now >= end_ns) break;
        // One message per ring per pass (a flooder gains nothing), randomized
        // start + direction per pass (see above).
        arb ^= arb << 13; arb ^= arb >> 7; arb ^= arb << 17;
        const int start = n_ > 0 ? static_cast<int>(arb % static_cast<std::uint64_t>(n_)) : 0;
        // Second draw for direction: a bit of the same word is not independent
        // of (word % n) for non-power-of-2 n, so pairwise 1/2 would be off by
        // ~2^-32. Immaterial, but a second step makes the proof exact.
        arb ^= arb << 13; arb ^= arb >> 7; arb ^= arb << 17;
        const int dir = (arb & 1) ? 1 : n_ - 1; // +1 or -1 mod n
        int found = 0;
        for (int k = 0; k < n_; ++k) {
            const int a = (start + k * dir) % n_;
            if (!in_[static_cast<std::size_t>(a)].try_pop(x.w)) continue;
            x.kind = Arrival::Kind::Order;
            x.agent = a;
            x.ts = clk_.now_ns();
            put(x);
            ++found;
        }
        if (found > 1) ++tied_passes_;
    }
    x.kind = Arrival::Kind::End;
    x.ts = clk_.now_ns();
    put(x);
}

MatchResult L2aEngine::run(MatchLog* log, L2aTape* tape) {
    if (!valid_) return build_result(core_, names_, market_.fair(), log);

    // The stream is plain process memory: both ends are ours.
    const auto free64 = [](void* p) { ::operator delete(p, std::align_val_t{64}); };
    const std::unique_ptr<void, decltype(free64)> mem(
        ::operator new(SpscRing<Arrival>::bytes_for(l2_.stream_cap), std::align_val_t{64}), free64);
    // Touch every page now. Otherwise the OS hands them over on first use, and the
    // watcher stalls for microseconds each time: measured on the Jetson, that
    // misordered 2-3% of orders sent more than 1.6 us apart (0.7% without it).
    std::memset(mem.get(), 0, SpscRing<Arrival>::bytes_for(l2_.stream_cap));
    const SpscRing<Arrival> in = SpscRing<Arrival>::create(mem.get(), l2_.stream_cap);
    SpscRing<Arrival> stream = SpscRing<Arrival>::attach(mem.get());

    std::thread watcher(&L2aEngine::watch, this, in, clk_.now_ns());
    Arrival x;
    for (;;) {
        if (!stream.try_pop(x)) continue;
        if (x.kind == Arrival::Kind::End) break;
        if (x.kind == Arrival::Kind::Tick) emit_tick(log, tape, x.ts);
        else                               apply_msg(log, tape, x.agent, x.w, x.ts);
    }
    watcher.join();

    md_.push(MdWire::end(x.ts));   // uses the reserved slot; always lands
    return build_result(core_, names_, market_.fair(), log);
}

L2aClient L2aClient::connect(const L2aConfig& l2, int participant) {
    L2aClient c;
    c.md_region_ = ShmRegion::open(l2.md_name().c_str(),
                                   BroadcastLog<MdWire>::bytes_for(l2.md_capacity));
    if (!c.md_region_.valid()) return c;
    c.md_ = BroadcastLog<MdWire>::attach(c.md_region_.data());

    const std::size_t ord_bytes = align64(SpscRing<OrderWire>::bytes_for(l2.order_ring_cap));
    const std::size_t ack_bytes = align64(SpscRing<AckWire>::bytes_for(l2.ack_ring_cap));
    c.p_region_ = ShmRegion::open(l2.participant_name(participant).c_str(),
                                  ord_bytes + ack_bytes);
    if (!c.p_region_.valid()) return c;
    c.orders_ = SpscRing<OrderWire>::attach(c.p_region_.data());
    c.acks_ = SpscRing<AckWire>::attach(static_cast<char*>(c.p_region_.data()) + ord_bytes);
    c.valid_ = c.md_.valid() && c.orders_.valid() && c.acks_.valid();
    return c;
}

MatchResult l2a_replay(const MatchConfig& cfg, const std::vector<std::string>& names,
                       const L2aTape& tape, MatchLog* log) {
    MatchCore core(cfg);
    core.init_agents(static_cast<int>(names.size()));
    Price last_fair = cfg.mu; // matches a live run with zero ticks
    std::vector<Trade> trades;
    std::vector<RejectRecord> rejects;
    for (const L2aTapeEvent& e : tape.events) {
        if (e.is_tick) {
            core.set_fair(e.fair);
            last_fair = e.fair;
            if (log) log->record_l2a_tick(e.ts, e.fair, core.book().snapshot());
        } else {
            trades.clear();
            rejects.clear();
            core.apply(e.msg, trades, rejects);
            if (log) log->record_l2a_apply(e.msg, trades, rejects);
        }
    }
    return build_result(core, names, last_fair, log);
}

} // namespace tp
