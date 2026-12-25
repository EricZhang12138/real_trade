#include "tp/book.hpp"
#include <iterator>

namespace tp {

std::map<Price, OrderBook::Level>::iterator OrderBook::best_level(Side consume_side) {
    auto& mp = side_map(consume_side);
    // consuming asks -> lowest price (begin); consuming bids -> highest (last).
    return consume_side == Side::Sell ? mp.begin() : std::prev(mp.end());
}

bool OrderBook::has_orders(Side consume_side) const {
    return !side_map(consume_side).empty();
}

Price OrderBook::best_price(Side consume_side) const {
    const auto& mp = side_map(consume_side);
    return consume_side == Side::Sell ? mp.begin()->first : std::prev(mp.end())->first;
}

Order& OrderBook::best_order(Side consume_side) {
    return best_level(consume_side)->second.front();
}

void OrderBook::reduce_best(Side consume_side, Qty q) {
    auto lvl = best_level(consume_side);
    Order& o = lvl->second.front();
    o.qty_open -= q;
    if (o.qty_open <= 0) {
        index_.erase(o.id);
        lvl->second.pop_front();
        if (lvl->second.empty()) side_map(consume_side).erase(lvl);
    }
}

void OrderBook::remove_best(Side consume_side) {
    auto lvl = best_level(consume_side);
    index_.erase(lvl->second.front().id);
    lvl->second.pop_front();
    if (lvl->second.empty()) side_map(consume_side).erase(lvl);
}

void OrderBook::post(const Order& o) {
    Level& lvl = side_map(o.side)[o.px];
    lvl.push_back(o);
    index_[o.id] = Loc{o.px, std::prev(lvl.end())};
}

std::optional<Order> OrderBook::cancel(OrderId id, AgentId owner) {
    auto it = index_.find(id);
    if (it == index_.end()) return std::nullopt;
    const Order o = *(it->second.it);
    if (o.owner != owner) return std::nullopt;
    auto& mp = side_map(o.side);
    auto lvlit = mp.find(it->second.px);
    lvlit->second.erase(it->second.it);
    if (lvlit->second.empty()) mp.erase(lvlit);
    index_.erase(it);
    return o;
}

BookSnapshot OrderBook::snapshot(int level) const {
    BookSnapshot s;
    s.level = level <= 1 ? 1 : (level >= 3 ? 3 : 2);
    const auto add = [&s](Price px, const Level& resting, std::vector<LevelView>& levels,
                          std::vector<OrderView>& orders) {
        Qty q = 0;
        for (const auto& o : resting) {                          // FIFO: first in the queue first
            q += o.qty_open;
            if (s.level == 3) orders.push_back({o.id, px, o.qty_open});
        }
        levels.push_back({px, q});
    };
    for (auto it = bids_.rbegin(); it != bids_.rend(); ++it) {   // highest bid first
        add(it->first, it->second, s.bids, s.bid_orders);
        if (s.level == 1) break;
    }
    for (auto it = asks_.begin(); it != asks_.end(); ++it) {     // lowest ask first
        add(it->first, it->second, s.asks, s.ask_orders);
        if (s.level == 1) break;
    }
    return s;
}

Qty OrderBook::level_qty(Side side, Price px) const {
    const auto& mp = side_map(side);
    const auto it = mp.find(px);
    Qty q = 0;
    if (it != mp.end())
        for (const auto& o : it->second) q += o.qty_open;
    return q;
}

std::vector<OpenOrder> OrderBook::orders_of(AgentId owner) const {
    std::vector<OpenOrder> out;
    for (const auto& [id, loc] : index_) {                       // ordered by OrderId
        const Order& o = *loc.it;
        if (o.owner == owner) out.push_back({o.id, o.side, o.px, o.qty_open});
    }
    return out;
}

} // namespace tp
