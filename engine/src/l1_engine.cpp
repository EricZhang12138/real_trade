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
    for (int a = 0; a < n; ++a)
        bots_[static_cast<std::size_t>(a)]->on_match_start(cfg_, a);
}

MatchResult L1Engine::run(MatchLog* /*log*/) {
    // B1: schedule one MarketTick per step of virtual time. (B2 will have each
    // tick also enqueue Deliver events to wake participants.)
    for (std::int64_t i = 1; i <= cfg_.num_steps; ++i)
        q_.push(i * l1_.tick_interval_ns, EvKind::MarketTick);

    fair_trace_.reserve(static_cast<std::size_t>(cfg_.num_steps));
    while (!q_.empty()) {
        const Event e = q_.pop();
        now_ = e.ts;
        switch (e.kind) {
        case EvKind::MarketTick: {
            const Price fair = market_.advance();
            core_.set_fair(fair);
            fair_trace_.push_back(fair);
            break;
        }
        case EvKind::Deliver:
        case EvKind::Apply:
        case EvKind::Timer:
            break;   // wired in B2
        }
    }

    // Settlement at the final fair (no trading yet in B1, so outcomes are flat).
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

    for (auto& b : bots_) b->on_match_end(res);
    return res;
}

} // namespace tp
