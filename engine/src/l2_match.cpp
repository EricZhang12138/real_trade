#include "tp/l2_match.hpp"
#include "tp/log.hpp"
#include "tp/rng.hpp"
#include <algorithm>
#include <thread>
#include <utility>

namespace tp {

namespace {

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

L2Match::L2Match(MatchConfig cfg, std::vector<std::string> names, L2Sink& sink)
    : names_(std::move(names)), sink_(sink), level_(cfg.data_level), ids_(cfg.seed), core_(cfg),
      market_(Market::of(cfg)) {
    core_.init_agents(static_cast<int>(names_.size()));
}

// What the last message did to the book, for everyone (docs/data-levels-design.md).
// Data level 3: one record per order it touched, with the size that order now
// has. Data level 2: one record per price it touched, with the total now resting
// there. Level 1 hears of the book at ticks only.
void L2Match::publish_book(std::int64_t ts) {
    if (level_ >= 3) {
        for (const BookChange& c : changes_) sink_.md(MdWire::order(ts, c.side, ids_.shown(c.id), c.px, c.open));
        return;
    }
    for (std::size_t i = 0; i < changes_.size(); ++i) {
        const BookChange& c = changes_[i];
        // Orders at one price are touched one after another: say that price once.
        if (i + 1 < changes_.size() && changes_[i + 1].side == c.side && changes_[i + 1].px == c.px) continue;
        sink_.md(MdWire::level(ts, c.side, c.px, core_.book().level_qty(c.side, c.px)));
    }
}

// A market tick: advance the seeded fair, broadcast the best levels to everyone
// at once, then record. The fair itself stays here: it goes to the tape and the
// maker metrics, never to the feed. Broadcast first — the feed should not wait
// for string building.
void L2Match::tick(MatchLog* log, L2aTape* tape, std::int64_t now) {
    const Price fair = market_.advance();
    core_.set_fair(fair);
    fair_trace_.push_back(fair);

    const BookSnapshot snap = core_.book().snapshot();
    Price bpx = 0, apx = 0;
    Qty bq = 0, aq = 0;
    if (!snap.bids.empty()) { bpx = snap.bids[0].px; bq = snap.bids[0].qty; }
    if (!snap.asks.empty()) { apx = snap.asks[0].px; aq = snap.asks[0].qty; }
    sink_.md(MdWire::tick(now, bpx, bq, apx, aq));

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
void L2Match::order(MatchLog* log, L2aTape* tape, int a, const OrderWire& w, std::int64_t ts) {
    const bool is_cancel = w.kind == 1;
    bool ok = w.kind == 0 || w.kind == 1;
    if (!is_cancel)
        ok = ok && w.qty > 0 && (w.side == 0 || w.side == 1) && (w.type >= 0 && w.type <= 2);
    if (!ok) {
        AckWire k;
        k.kind = 1; k.reason = 2; k.ts = ts; k.tag = w.tag; k.px = w.px; k.qty = w.qty;
        sink_.ack(a, k);
        return;
    }

    SeqMsg m;
    m.ts = ts;
    m.seq = next_seq_++;
    m.agent = a;
    if (is_cancel) {
        m.is_cancel = true;
        m.cancel_id = ids_.real(w.cancel_id);     // the id a participant names is the one it was shown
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
    changes_.clear();
    core_.apply(m, trades_, rejects_, &stp_, level_ >= 2 ? &changes_ : nullptr);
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
            sink_.ack(a, k);
        } else if (core_.next_oid() != oid_before) {
            AckWire k;
            k.kind = 0; k.ts = ts; k.oid = ids_.shown(oid_before); k.tag = w.tag;
            k.px = w.px; k.qty = w.qty;
            sink_.ack(a, k);
        }
    }
    // Self-trade prevention silently removed these resting orders of OURS —
    // tell the participant (kind 3), or its book tracking desyncs for good.
    for (const OrderId dropped : stp_) {
        AckWire k;
        k.kind = 3; k.ts = ts; k.oid = ids_.shown(dropped);
        sink_.ack(a, k);
    }
    // The book before the trades: a bot that hears of a trade then already has
    // the book as that trade left it.
    if (!changes_.empty()) publish_book(ts);
    for (const Trade& t : trades_) {
        const Side taker_side = t.taker_side;
        sink_.md(MdWire::trade(ts, t.px, t.qty, taker_side));

        AckWire tf; // taker (the applied agent)
        tf.kind = 2; tf.ts = ts; tf.oid = ids_.shown(t.taker); tf.px = t.px; tf.qty = t.qty;
        tf.side = static_cast<std::int32_t>(taker_side);
        sink_.ack(a, tf);

        const AgentId mk = (t.buyer == a) ? t.seller : t.buyer; // maker side
        AckWire mf;
        mf.kind = 2; mf.ts = ts; mf.oid = ids_.shown(t.maker); mf.px = t.px; mf.qty = t.qty;
        mf.side = static_cast<std::int32_t>(opposite(taker_side));
        sink_.ack(mk, mf);
    }
}

MatchResult L2Match::run(SpscRing<Arrival> stream, MatchLog* log, L2aTape* tape, bool yield_idle) {
    Arrival x;
    for (;;) {
        if (!stream.try_pop(x)) {
            if (yield_idle) std::this_thread::yield();
            continue;
        }
        switch (x.kind) {
        case Arrival::Kind::Tick:  tick(log, tape, x.ts); break;
        case Arrival::Kind::Order: order(log, tape, x.agent, x.w, x.ts); break;
        case Arrival::Kind::Refuse: {
            AckWire k;
            k.kind = 1; k.reason = 3; k.ts = x.ts; k.tag = x.w.tag; k.px = x.w.px; k.qty = x.w.qty;
            sink_.ack(x.agent, k);
            break;
        }
        case Arrival::Kind::End:
            sink_.md(MdWire::end(x.ts));
            return result(log);
        }
    }
}

MatchResult L2Match::result(MatchLog* log) const {
    return build_result(core_, names_, market_.fair(), log);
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
