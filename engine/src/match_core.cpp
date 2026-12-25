#include "tp/match_core.hpp"
#include <algorithm>

namespace tp {

bool MatchCore::passes_limit(AgentId a, Side side, Qty qty) const {
    const AgentState& st = agents_[static_cast<std::size_t>(a)];
    const Qty limit = limit_[static_cast<std::size_t>(a)];
    if (side == Side::Buy) return st.position + st.open_buy + qty <= limit;
    return st.position - (st.open_sell + qty) >= -limit;
}

void MatchCore::inc_exposure(AgentId a, Side s, Qty q) {
    if (s == Side::Buy) agents_[static_cast<std::size_t>(a)].open_buy += q;
    else                agents_[static_cast<std::size_t>(a)].open_sell += q;
}
void MatchCore::dec_exposure(AgentId a, Side s, Qty q) {
    if (s == Side::Buy) agents_[static_cast<std::size_t>(a)].open_buy -= q;
    else                agents_[static_cast<std::size_t>(a)].open_sell -= q;
}

void MatchCore::apply_fill(AgentId buyer, AgentId seller, Price px, Qty qty,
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

void MatchCore::submit(AgentId a, const NewOrder& no,
                       std::vector<Trade>& trades, std::vector<RejectRecord>& rejects,
                       std::vector<OrderId>* stp_cancels, std::vector<BookChange>* changes) {
    // Validation BEFORE passes_limit: with unbounded qty the limit sum itself
    // wraps (signed overflow = UB, and the wrapped sum passes the check), and
    // unbounded px overflows notional/fees/spread_earned downstream. A px of
    // zero or less would also let fees mint cash (negative notional). Reason 2.
    const bool bad_px = no.type != OrderType::Market &&
                        (no.px < cfg_.px_min || no.px > cfg_.px_max);
    if (no.qty <= 0 || no.qty > cfg_.qty_max || bad_px) {
        rejects.push_back(RejectRecord{a, 2, no.side, no.px, no.qty});
        return;
    }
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
        if (inc.type != OrderType::Market) {
            const bool crosses = (inc.side == Side::Buy) ? (bpx <= inc.px) : (bpx >= inc.px);
            if (!crosses) break;
        }
        Order& maker = book_.best_order(consume);
        if (maker.owner == a) {                       // self-trade prevention: drop resting
            if (stp_cancels) stp_cancels->push_back(maker.id);
            if (changes) changes->push_back({maker.id, maker.side, maker.px, 0});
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
        trades.push_back(Trade{clock_++, tpx, traded, buyer, seller, mkrid, inc.id, inc.side});
        trades.back().number = ++trade_count_;
        apply_fill(buyer, seller, tpx, traded, a, mkr);
        dec_exposure(mkr, mkside, traded);
        // Maker (resting side) market-making metrics vs. the current fair.
        const Price edge = (mkside == Side::Sell) ? (tpx - cur_fair_) : (cur_fair_ - tpx);
        AgentState& mst = agents_[static_cast<std::size_t>(mkr)];
        mst.maker_volume += traded;
        mst.spread_earned += edge * traded;
        total_volume_ += traded;
        inc.qty_open -= traded;
        if (changes) changes->push_back({mkrid, mkside, tpx, maker.qty_open - traded});
        book_.reduce_best(consume, traded);
    }

    if (inc.type == OrderType::Limit && inc.qty_open > 0) {
        book_.post(inc);
        inc_exposure(a, inc.side, inc.qty_open);
        if (changes) changes->push_back({inc.id, inc.side, inc.px, inc.qty_open});
    }
    // A Market or Ioc remainder (if any) is discarded.
}

void MatchCore::do_cancel(AgentId a, OrderId id, std::vector<BookChange>* changes) {
    auto removed = book_.cancel(id, a);
    if (!removed) return;                             // unknown or not owned: nothing happens
    dec_exposure(a, removed->side, removed->qty_open);
    if (changes) changes->push_back({removed->id, removed->side, removed->px, 0});
}

void MatchCore::apply(const SeqMsg& m,
                      std::vector<Trade>& trades, std::vector<RejectRecord>& rejects,
                      std::vector<OrderId>* stp_cancels, std::vector<BookChange>* changes) {
    // The L2a replay path reconstructs SeqMsgs from an external tape — a
    // corrupt/forged agent id must not become an out-of-bounds write.
    if (m.agent < 0 || static_cast<std::size_t>(m.agent) >= agents_.size()) return;
    if (m.is_cancel) do_cancel(m.agent, m.cancel_id, changes);
    else             submit(m.agent, m.order, trades, rejects, stp_cancels, changes);
}

} // namespace tp
