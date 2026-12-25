#include "tp/l1_engine.hpp"
#include "tp/log.hpp"
#include <algorithm>
#include <utility>

namespace tp {

L1Engine::L1Engine(MatchConfig cfg, L1Config l1,
                   std::vector<std::unique_ptr<Agent>> agents,
                   std::vector<std::string> names)
    : cfg_(std::move(cfg)),
      l1_(l1),
      bots_(std::move(agents)),
      names_(std::move(names)),
      core_(cfg_),
      market_(Market::of(cfg_)),
      ids_(cfg_.seed) {
    clamp_config(cfg_);                 // what the agents are told is what the core plays by
    const int n = static_cast<int>(bots_.size());
    core_.init_agents(n);
    wake_rng_ = make_stream(cfg_.seed, "l1:wake");
    deliver_rng_ = make_stream(cfg_.seed, "l1:deliver");
    latency_.assign(static_cast<std::size_t>(n), l1_.default_compute_latency_ns);
    wake_.resize(static_cast<std::size_t>(n));
    for (int a = 0; a < n; ++a) {
        streams_.push_back(agent_stream(cfg_.seed, static_cast<std::uint64_t>(a)));
        arrival_rng_.push_back(make_stream(cfg_.seed, "l1:arrival", static_cast<std::uint64_t>(a)));
        bots_[static_cast<std::size_t>(a)]->on_match_start(cfg_, a);
        if (const Qty own = bots_[static_cast<std::size_t>(a)]->position_limit(); own > 0)
            core_.set_position_limit(a, own);
        wake_[static_cast<std::size_t>(a)].mask = bots_[static_cast<std::size_t>(a)]->wake_mask();
    }
}

std::vector<Trade> L1Engine::recent_trades() const {
    std::vector<Trade> v;
    for (const auto& t : recent_) v.insert(v.end(), t.begin(), t.end());
    v.insert(v.end(), cur_trades_.begin(), cur_trades_.end());   // empty right at a tick
    return v;
}

Observation L1Engine::make_obs(AgentId a, const BookSnapshot& snap,
                               const std::vector<Trade>& recent) const {
    Observation obs;
    obs.step = tick_index_;
    obs.steps_remaining = cfg_.num_steps - tick_index_ - 1;
    obs.book = snap;
    obs.recent_trades = recent;
    obs.position = core_.state(a).position;
    obs.cash = core_.state(a).cash;
    obs.own_orders = core_.book().orders_of(a);
    ids_.show(obs.own_orders);
    return obs;
}

BookSnapshot L1Engine::shown_book() const {
    BookSnapshot s = core_.book().snapshot(cfg_.data_level);
    ids_.show(s);
    return s;
}

// Data seen now reaches the participant after feed_latency; it can start on it
// only once its previous handler has finished.
bool L1Engine::busy(AgentId a) const {
    return now_ + l1_.feed_latency_ns < wake_[static_cast<std::size_t>(a)].busy_until;
}

void L1Engine::queue_deliver(AgentId a) {
    WakeState& w = wake_[static_cast<std::size_t>(a)];
    if (w.queued) return;                                 // joins the batch already due
    w.queued = true;
    q_.push(std::max(now_, w.busy_until - l1_.feed_latency_ns), EvKind::Deliver, a);
}

// Fisher-Yates. Whoever is enqueued first wins a tie on ts, so a fixed index
// order would hand agent 0 every race against an equal-latency rival.
void L1Engine::shuffle(std::vector<AgentId>& who, Rng& rng) {
    for (std::size_t i = who.size(); i > 1; --i)
        std::swap(who[i - 1], who[static_cast<std::size_t>(rng.below(i))]);
}

// Schedule what a handler returned. Cancels go before new orders at the same
// arrival ts; the queue's enqueue-order seq keeps them in intent order.
void L1Engine::send(AgentId a, const Action& act) {
    const auto ai = static_cast<std::size_t>(a);
    std::int64_t ts_arr = now_ + l1_.feed_latency_ns;
    if (bots_[ai]->random_arrival()) {
        ts_arr += arrival_rng_[ai].uniform(0, l1_.tick_interval_ns - 1);   // not compute: never busy
    } else {
        // Phase C [D-C3]: a metered agent reports this call's measured cost;
        // unmetered agents (-1) keep their declared/default latency.
        const std::int64_t metered = bots_[ai]->last_compute_ns();
        ts_arr += metered >= 0 ? metered : latency_[ai];
        wake_[ai].busy_until = ts_arr;
    }
    for (OrderId cid : act.cancels)           // the id an agent names is the one it was shown
        q_.push(ts_arr, EvKind::Apply, a, SeqMsg{ts_arr, 0, a, true, NewOrder{}, ids_.real(cid)});
    for (const NewOrder& no : act.orders)
        q_.push(ts_arr, EvKind::Apply, a, SeqMsg{ts_arr, 0, a, false, no, 0});
}

void L1Engine::run_tick(AgentId a, const Observation& obs) {
    const auto ai = static_cast<std::size_t>(a);
    send(a, bots_[ai]->act(obs, streams_[ai]));
    if (!wake_[ai].pending.empty()) queue_deliver(a);     // events left over from before the tick
}

// A market tick: roll recent trades, advance the hidden fair, then wake every
// participant with the fresh book and trades. Everyone woken at this tick sees the same book
// snapshot; each one's emitted orders are scheduled to reach the matcher at
// now + feed_latency + its own compute latency.
void L1Engine::on_tick(MatchLog* log) {
    const int n = static_cast<int>(bots_.size());
    ++tick_index_;

    recent_.push_back(std::move(cur_trades_));
    cur_trades_.clear();
    while (static_cast<int>(recent_.size()) > cfg_.recent_trades_k) recent_.pop_front();

    const Price fair = market_.advance();
    core_.set_fair(fair);
    fair_trace_.push_back(fair);

    // The log holds the whole book by price whatever the players are shown;
    // only a level 1 view lacks it.
    const BookSnapshot snap = shown_book();
    if (log) {
        if (snap.level >= 2) log->record_l1_tick(now_, fair, snap);
        else                 log->record_l1_tick(now_, fair, core_.book().snapshot());
    }
    const std::vector<Trade> recent = recent_trades();

    std::vector<AgentId> order(static_cast<std::size_t>(n));
    for (int a = 0; a < n; ++a) order[static_cast<std::size_t>(a)] = a;
    shuffle(order, wake_rng_);

    for (const AgentId a : order) {
        WakeState& w = wake_[static_cast<std::size_t>(a)];
        w.wakes = 0;
        if (busy(a)) {                                    // still computing: gets the tick when free
            w.missed_tick = true;
            queue_deliver(a);
        } else {
            run_tick(a, make_obs(a, snap, recent));
        }
    }
}

// A participant is free: hand it the tick it missed, else its batched wake-ups.
void L1Engine::on_deliver(AgentId a) {
    const auto ai = static_cast<std::size_t>(a);
    WakeState& w = wake_[ai];
    w.queued = false;
    if (busy(a)) { queue_deliver(a); return; }            // a tick got in first
    if (w.missed_tick) {
        w.missed_tick = false;
        run_tick(a, make_obs(a, shown_book(), recent_trades()));
        return;
    }
    if (w.pending.empty() || w.wakes >= l1_.max_wakes_per_tick) return;   // rest waits for the next tick
    ++w.wakes;
    const Wake batch = std::exchange(w.pending, Wake{});
    send(a, bots_[ai]->on_wake(make_obs(a, shown_book(), recent_trades()), batch, streams_[ai]));
}

// An order reaches the matcher; whoever asked to hear about the result is woken.
void L1Engine::on_apply(const Event& e, MatchLog* log) {
    std::vector<Trade> trades;
    std::vector<RejectRecord> rejects;
    core_.apply(e.msg, trades, rejects);
    cur_trades_.insert(cur_trades_.end(), trades.begin(), trades.end());
    if (log) {
        const Price px = e.msg.is_cancel ? static_cast<Price>(e.msg.cancel_id) : e.msg.order.px;
        const Qty   q  = e.msg.is_cancel ? 0 : e.msg.order.qty;
        log->record_l1_apply(e.ts, e.seq, e.msg.agent, e.msg.is_cancel, px, q, trades, rejects);
    }
    if (trades.empty() && rejects.empty()) return;

    std::vector<AgentId> woken;
    for (std::size_t ai = 0; ai < wake_.size(); ++ai) {
        WakeState& w = wake_[ai];
        if (!w.mask) continue;
        const auto a = static_cast<AgentId>(ai);
        bool hit = false;
        for (const Trade& t : trades) {
            if (w.mask & kWakeTrade) { w.pending.trades.push_back(t); hit = true; }
            if ((w.mask & kWakeFill) && (t.buyer == a || t.seller == a)) {
                w.pending.fills.push_back(Fill{ids_.shown(a == e.msg.agent ? t.taker : t.maker),
                                               t.buyer == a ? Side::Buy : Side::Sell, t.px, t.qty});
                hit = true;
            }
        }
        if ((w.mask & kWakeReject) && a == e.msg.agent && !rejects.empty()) {
            w.pending.rejects.insert(w.pending.rejects.end(), rejects.begin(), rejects.end());
            hit = true;
        }
        if (hit) woken.push_back(a);
    }
    shuffle(woken, deliver_rng_);
    for (const AgentId a : woken) queue_deliver(a);
}

MatchResult L1Engine::run(MatchLog* log) {
    for (std::int64_t i = 1; i <= cfg_.num_steps; ++i)
        q_.push(i * l1_.tick_interval_ns, EvKind::MarketTick);
    fair_trace_.reserve(static_cast<std::size_t>(cfg_.num_steps));

    while (!q_.empty()) {
        const Event e = q_.pop();
        now_ = e.ts;
        switch (e.kind) {
        case EvKind::MarketTick:
            on_tick(log);
            break;
        case EvKind::Apply:
            on_apply(e, log);
            break;
        case EvKind::Deliver:
            on_deliver(e.who);
            break;
        case EvKind::Timer:
            break;   // reserved: strategy timers are parked (TODO.md)
        }
    }

    const int n = static_cast<int>(bots_.size());
    const Price ff = market_.fair();
    MatchResult res;
    res.final_fair = ff;
    res.total_volume = core_.total_volume();
    res.outcomes.resize(static_cast<std::size_t>(n));
    for (int a = 0; a < n; ++a) {
        const AgentState& st = core_.state(a);
        AgentOutcome o;
        o.id = a;
        o.name = names_[static_cast<std::size_t>(a)];
        o.position = st.position;
        o.cash = st.cash;
        o.pnl = st.cash + st.position * ff;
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
    for (auto& b : bots_) b->on_match_end(res);
    return res;
}

} // namespace tp
