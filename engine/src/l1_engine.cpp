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
      market_(cfg_, make_stream(cfg_.seed, "market")) {
    const int n = static_cast<int>(bots_.size());
    core_.init_agents(n);
    wake_rng_ = make_stream(cfg_.seed, "l1:wake");
    latency_.assign(static_cast<std::size_t>(n), l1_.default_compute_latency_ns);
    for (int a = 0; a < n; ++a) {
        streams_.push_back(make_stream(cfg_.seed, "agent", static_cast<std::uint64_t>(a)));
        signal_rng_.push_back(make_stream(cfg_.seed, "signal", static_cast<std::uint64_t>(a)));
        bots_[static_cast<std::size_t>(a)]->on_match_start(cfg_, a);
    }
}

// A market tick: roll recent trades, advance the continuous fair, then wake every
// participant with the fresh data. Everyone woken at this tick sees the same book
// snapshot; each one's emitted orders are scheduled to reach the matcher at
// now + feed_latency + its own compute latency.
void L1Engine::on_tick(MatchLog* log) {
    const int n = static_cast<int>(bots_.size());

    recent_.push_back(std::move(cur_trades_));
    cur_trades_.clear();
    while (static_cast<int>(recent_.size()) > cfg_.recent_trades_k) recent_.pop_front();

    const Price fair = market_.advance();
    core_.set_fair(fair);
    fair_trace_.push_back(fair);

    const BookSnapshot snap = core_.book().snapshot();
    if (log) log->record_l1_tick(now_, fair, snap);

    std::vector<Trade> recent;
    for (const auto& v : recent_) recent.insert(recent.end(), v.begin(), v.end());

    std::vector<Price> signal(static_cast<std::size_t>(n));
    for (int a = 0; a < n; ++a)
        signal[static_cast<std::size_t>(a)] =
            fair + noise(signal_rng_[static_cast<std::size_t>(a)], cfg_.signal_sigma);

    // Wake order is seed-shuffled per tick: equal-latency arrivals tie on
    // (ts, enqueue-seq), so a fixed index order would hand agent 0 every
    // pick-off/queue race against an equal-latency rival — the exact bias
    // L0's per-step shuffle exists to kill. Fisher-Yates on its own stream.
    std::vector<int> wake(static_cast<std::size_t>(n));
    for (int a = 0; a < n; ++a) wake[static_cast<std::size_t>(a)] = a;
    for (int i = n - 1; i > 0; --i) {
        const int j = static_cast<int>(wake_rng_.below(static_cast<std::uint64_t>(i + 1)));
        std::swap(wake[static_cast<std::size_t>(i)], wake[static_cast<std::size_t>(j)]);
    }

    for (const int a : wake) {
        Observation obs;
        obs.step = tick_index_;
        obs.steps_remaining = cfg_.num_steps - tick_index_ - 1;
        obs.book = snap;
        obs.recent_trades = recent;
        obs.signal = signal[static_cast<std::size_t>(a)];
        obs.position = core_.state(a).position;
        obs.cash = core_.state(a).cash;
        obs.own_orders = core_.book().orders_of(a);

        const Action act = bots_[static_cast<std::size_t>(a)]->act(
            obs, streams_[static_cast<std::size_t>(a)]);

        // Phase C [D-C3]: a metered agent reports this act's measured cost;
        // unmetered agents (-1) keep their declared/default latency.
        const std::int64_t metered = bots_[static_cast<std::size_t>(a)]->last_compute_ns();
        const std::int64_t lat =
            metered >= 0 ? metered : latency_[static_cast<std::size_t>(a)];
        const std::int64_t ts_arr = now_ + l1_.feed_latency_ns + lat;
        // cancels before new orders, same arrival ts; the queue's enqueue-order
        // seq keeps them in intent order when latencies tie.
        for (OrderId cid : act.cancels)
            q_.push(ts_arr, EvKind::Apply, a, MdKind::Signal,
                    SeqMsg{ts_arr, 0, a, true, NewOrder{}, cid});
        for (const NewOrder& no : act.orders)
            q_.push(ts_arr, EvKind::Apply, a, MdKind::Signal,
                    SeqMsg{ts_arr, 0, a, false, no, 0});
    }
    ++tick_index_;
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
        case EvKind::Apply: {
            std::vector<Trade> trades;
            std::vector<RejectRecord> rejects;
            core_.apply(e.msg, trades, rejects);
            for (const Trade& t : trades) cur_trades_.push_back(t);
            if (log) {
                const Price px = e.msg.is_cancel ? static_cast<Price>(e.msg.cancel_id) : e.msg.order.px;
                const Qty   q  = e.msg.is_cancel ? 0 : e.msg.order.qty;
                log->record_l1_apply(e.ts, e.seq, e.msg.agent, e.msg.is_cancel, px, q, trades, rejects);
            }
            break;
        }
        case EvKind::Deliver:
        case EvKind::Timer:
            break;   // reserved for the Python event SDK (B3)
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
