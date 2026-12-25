#include "tp/engine.hpp"
#include "tp/log.hpp"
#include <algorithm>
#include <numeric>
#include <utility>

namespace tp {

Engine::Engine(MatchConfig cfg,
               std::vector<std::unique_ptr<Agent>> agents,
               std::vector<std::string> names)
    : cfg_(std::move(cfg)),
      bots_(std::move(agents)),
      names_(std::move(names)),
      core_(cfg_),
      market_(Market::of(cfg_)),
      ids_(cfg_.seed) {
    clamp_config(cfg_);                 // what the agents are told is what the core plays by
    const int n = static_cast<int>(bots_.size());
    core_.init_agents(n);
    shuffle_rng_ = make_stream(cfg_.seed, "match:shuffle");
    for (int a = 0; a < n; ++a) {
        streams_.push_back(agent_stream(cfg_.seed, static_cast<std::uint64_t>(a)));
        bots_[static_cast<std::size_t>(a)]->on_match_start(cfg_, a);
        if (const Qty own = bots_[static_cast<std::size_t>(a)]->position_limit(); own > 0)
            core_.set_position_limit(a, own);
    }
}

void Engine::step_once(std::int64_t step, MatchLog* log) {
    const int n = static_cast<int>(bots_.size());
    const Price fair = market_.advance();             // hidden: no agent is handed it
    core_.set_fair(fair);                             // for maker metrics this step

    BookSnapshot snap = core_.book().snapshot(cfg_.data_level);   // what the players are shown
    ids_.show(snap);                                              // with every order id scrambled
    std::vector<Trade> recent;
    for (const auto& v : recent_) recent.insert(recent.end(), v.begin(), v.end());

    std::vector<Action> actions(static_cast<std::size_t>(n));
    for (int a = 0; a < n; ++a) {
        Observation obs;
        obs.step = step;
        obs.steps_remaining = cfg_.num_steps - step - 1;
        obs.book = snap;
        obs.recent_trades = recent;
        obs.position = core_.state(a).position;
        obs.cash = core_.state(a).cash;
        obs.own_orders = core_.book().orders_of(a);
        ids_.show(obs.own_orders);
        actions[static_cast<std::size_t>(a)] =
            bots_[static_cast<std::size_t>(a)]->act(obs, streams_[static_cast<std::size_t>(a)]);
    }

    // Fisher-Yates over agent indices -> fair cross-agent priority, seeded.
    std::vector<int> order(static_cast<std::size_t>(n));
    std::iota(order.begin(), order.end(), 0);
    for (int i = n - 1; i > 0; --i) {
        const int j = static_cast<int>(shuffle_rng_.below(static_cast<std::uint64_t>(i + 1)));
        std::swap(order[static_cast<std::size_t>(i)], order[static_cast<std::size_t>(j)]);
    }

    // Flatten the round into one sequenced message stream: each agent's block in
    // shuffled order, cancels before orders, all sharing this step's virtual ts.
    // The core applies them in exactly this order (== the former in-place loop),
    // so the canonical log stays bit-identical. seq is the intra-step apply order.
    std::vector<Trade> step_trades;
    std::vector<RejectRecord> rejects;
    Seq seq = 0;
    for (int a : order) {
        const Action& act = actions[static_cast<std::size_t>(a)];
        for (OrderId cid : act.cancels)       // the id an agent names is the one it was shown
            core_.apply(SeqMsg{step, seq++, a, true, NewOrder{}, ids_.real(cid)}, step_trades, rejects);
        for (const NewOrder& no : act.orders)
            core_.apply(SeqMsg{step, seq++, a, false, no, 0}, step_trades, rejects);
    }

    recent_.push_back(step_trades);
    while (static_cast<int>(recent_.size()) > cfg_.recent_trades_k) recent_.pop_front();

    if (log) log->record_step(step, fair, core_.book().snapshot(), step_trades, rejects);
}

MatchResult Engine::run(MatchLog* log) {
    for (std::int64_t s = 0; s < cfg_.num_steps; ++s) step_once(s, log);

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
        o.pnl = st.cash + st.position * ff;        // settle at final fair
        o.maker_volume = st.maker_volume;
        o.spread_earned = st.spread_earned;
        res.outcomes[static_cast<std::size_t>(a)] = o;
    }
    std::sort(res.outcomes.begin(), res.outcomes.end(),
              [](const AgentOutcome& x, const AgentOutcome& y) {
                  if (x.pnl != y.pnl) return x.pnl > y.pnl;
                  return x.id < y.id;                 // deterministic tie-break
              });
    for (int i = 0; i < n; ++i) res.outcomes[static_cast<std::size_t>(i)].rank = i + 1;

    if (log) { log->record_result(res); res.log_hash = log->hash(); }
    for (auto& b : bots_) b->on_match_end(res);
    return res;
}

} // namespace tp
