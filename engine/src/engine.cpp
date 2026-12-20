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
      market_(cfg_, make_stream(cfg_.seed, "market")) {
    const int n = static_cast<int>(bots_.size());
    agents_.resize(static_cast<std::size_t>(n));
    shuffle_rng_ = make_stream(cfg_.seed, "match:shuffle");
    for (int a = 0; a < n; ++a) {
        streams_.push_back(make_stream(cfg_.seed, "agent", static_cast<std::uint64_t>(a)));
        signal_rng_.push_back(make_stream(cfg_.seed, "signal", static_cast<std::uint64_t>(a)));
        bots_[static_cast<std::size_t>(a)]->on_match_start(cfg_, a);
    }
}

bool Engine::passes_limit(AgentId a, Side side, Qty qty) const {
    const AgentState& st = agents_[static_cast<std::size_t>(a)];
    if (side == Side::Buy) return st.position + st.open_buy + qty <= cfg_.position_limit;
    return st.position - (st.open_sell + qty) >= -cfg_.position_limit;
}

void Engine::inc_exposure(AgentId a, Side s, Qty q) {
    if (s == Side::Buy) agents_[static_cast<std::size_t>(a)].open_buy += q;
    else                agents_[static_cast<std::size_t>(a)].open_sell += q;
}
void Engine::dec_exposure(AgentId a, Side s, Qty q) {
    if (s == Side::Buy) agents_[static_cast<std::size_t>(a)].open_buy -= q;
    else                agents_[static_cast<std::size_t>(a)].open_sell -= q;
}

void Engine::apply_fill(AgentId buyer, AgentId seller, Price px, Qty qty,
                        AgentId taker, AgentId maker) {
    const Cash notional = px * qty;
    auto& B = agents_[static_cast<std::size_t>(buyer)];
    auto& S = agents_[static_cast<std::size_t>(seller)];
    B.position += qty;  B.cash -= notional;
    S.position -= qty;  S.cash += notional;
    if (cfg_.taker_fee_bps)
        agents_[static_cast<std::size_t>(taker)].cash -= round_div(notional * cfg_.taker_fee_bps, 10000);
    if (cfg_.maker_fee_bps)
        agents_[static_cast<std::size_t>(maker)].cash -= round_div(notional * cfg_.maker_fee_bps, 10000);
}

void Engine::submit(AgentId a, const NewOrder& no,
                    std::vector<Trade>& trades, std::vector<RejectRecord>& rejects) {
    if (no.qty <= 0) return;
    if (!passes_limit(a, no.side, no.qty)) {
        rejects.push_back(RejectRecord{a, 1, no.side, no.px, no.qty});
        return;
    }
    Order inc;
    inc.id = next_oid_++;
    inc.owner = a;
    inc.side = no.side;
    inc.type = no.type;
    inc.px = no.px;
    inc.qty_open = no.qty;
    inc.seq = clock_++;

    const Side consume = opposite(no.side);
    while (inc.qty_open > 0 && book_.has_orders(consume)) {
        const Price bpx = book_.best_price(consume);
        if (inc.type == OrderType::Limit) {
            const bool crosses = (inc.side == Side::Buy) ? (bpx <= inc.px) : (bpx >= inc.px);
            if (!crosses) break;
        }
        Order& maker = book_.best_order(consume);
        if (maker.owner == a) {                       // self-trade prevention: drop resting
            dec_exposure(maker.owner, maker.side, maker.qty_open);
            book_.remove_best(consume);
            continue;
        }
        const Qty     traded = std::min(inc.qty_open, maker.qty_open);
        const Price   tpx    = maker.px;              // trade at the resting price
        const AgentId mkr    = maker.owner;
        const OrderId mkrid  = maker.id;
        const Side    mkside = maker.side;
        const AgentId buyer  = (inc.side == Side::Buy) ? a : mkr;
        const AgentId seller = (inc.side == Side::Buy) ? mkr : a;
        trades.push_back(Trade{clock_++, tpx, traded, buyer, seller, mkrid, inc.id});
        apply_fill(buyer, seller, tpx, traded, a, mkr);
        dec_exposure(mkr, mkside, traded);
        // Maker (resting side) market-making metrics vs. the step's fair.
        const Price edge = (mkside == Side::Sell) ? (tpx - cur_fair_) : (cur_fair_ - tpx);
        AgentState& mst = agents_[static_cast<std::size_t>(mkr)];
        mst.maker_volume += traded;
        mst.spread_earned += edge * traded;
        total_volume_ += traded;
        inc.qty_open -= traded;
        book_.reduce_best(consume, traded);
    }

    if (inc.type == OrderType::Limit && inc.qty_open > 0) {
        book_.post(inc);
        inc_exposure(a, inc.side, inc.qty_open);
    }
    // Market remainder (if any) is discarded (IOC).
}

void Engine::do_cancel(AgentId a, OrderId id) {
    auto removed = book_.cancel(id, a);
    if (removed) dec_exposure(a, removed->side, removed->qty_open);
    // else: no-op (unknown or not owned)
}

void Engine::step_once(std::int64_t step, MatchLog* log) {
    const int n = static_cast<int>(bots_.size());
    const Price fair = market_.advance();
    cur_fair_ = fair;                                 // for maker metrics this step

    std::vector<Price> signal(static_cast<std::size_t>(n));
    for (int a = 0; a < n; ++a)
        signal[static_cast<std::size_t>(a)] =
            fair + noise(signal_rng_[static_cast<std::size_t>(a)], cfg_.signal_sigma);

    const BookSnapshot snap = book_.snapshot();
    std::vector<Trade> recent;
    for (const auto& v : recent_) recent.insert(recent.end(), v.begin(), v.end());

    std::vector<Action> actions(static_cast<std::size_t>(n));
    for (int a = 0; a < n; ++a) {
        Observation obs;
        obs.step = step;
        obs.steps_remaining = cfg_.num_steps - step - 1;
        obs.book = snap;
        obs.recent_trades = recent;
        obs.signal = signal[static_cast<std::size_t>(a)];
        obs.position = agents_[static_cast<std::size_t>(a)].position;
        obs.cash = agents_[static_cast<std::size_t>(a)].cash;
        obs.own_orders = book_.orders_of(a);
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

    std::vector<Trade> step_trades;
    std::vector<RejectRecord> rejects;
    for (int a : order) {
        const Action& act = actions[static_cast<std::size_t>(a)];
        for (OrderId cid : act.cancels) do_cancel(a, cid);
        for (const NewOrder& no : act.orders) submit(a, no, step_trades, rejects);
    }

    recent_.push_back(step_trades);
    while (static_cast<int>(recent_.size()) > cfg_.recent_trades_k) recent_.pop_front();

    if (log) log->record_step(step, fair, book_.snapshot(), step_trades, rejects);
}

MatchResult Engine::run(MatchLog* log) {
    for (std::int64_t s = 0; s < cfg_.num_steps; ++s) step_once(s, log);

    const int n = static_cast<int>(bots_.size());
    const Price ff = market_.fair();
    MatchResult res;
    res.final_fair = ff;
    res.total_volume = total_volume_;
    res.outcomes.resize(static_cast<std::size_t>(n));
    for (int a = 0; a < n; ++a) {
        const AgentState& st = agents_[static_cast<std::size_t>(a)];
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
