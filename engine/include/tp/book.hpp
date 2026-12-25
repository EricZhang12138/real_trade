#pragma once
#include <list>
#include <map>
#include <optional>
#include <vector>
#include "tp/types.hpp"
#include "tp/agent.hpp"

namespace tp {

// Price-time priority limit order book. Both sides are stored in ordered maps
// keyed ascending by price; best bid = highest, best ask = lowest. Within a
// level, orders rest FIFO (arrival order == ascending Seq). Only ordered
// containers are used, so nothing about iteration can perturb an outcome.
//
// Matching itself lives in the Engine (it needs agent position/cash/fees); the
// book exposes just enough to walk and mutate the best level.
class OrderBook {
public:
    using Level = std::list<Order>;

    // `consume_side` is the side being matched against: a Buy consumes asks,
    // a Sell consumes bids. For these accessors pass the side holding liquidity.
    bool   has_orders(Side consume_side) const;
    Price  best_price(Side consume_side) const;   // precondition: has_orders
    Order& best_order(Side consume_side);         // front (highest priority) of best level

    void reduce_best(Side consume_side, Qty q);   // reduce front by q; drop it when fully filled
    void remove_best(Side consume_side);          // drop front outright (self-trade prevention)

    void post(const Order& o);                               // rest an order (id & seq preset)
    std::optional<Order> cancel(OrderId id, AgentId owner);  // remove iff owned; returns it

    // The book at a data level: 1 = best price each side, 2 = every price,
    // 3 = every price and every order (below 1 counts as 1, above 3 as 3).
    BookSnapshot            snapshot(int level = 2) const;
    Qty                     level_qty(Side side, Price px) const;  // total resting at one price (0 = none)
    std::vector<OpenOrder>  orders_of(AgentId owner) const;  // deterministic (ordered by OrderId)

private:
    struct Loc { Price px; Level::iterator it; };

    std::map<Price, Level> bids_;    // best = highest price
    std::map<Price, Level> asks_;    // best = lowest price
    std::map<OrderId, Loc> index_;   // id -> location (ordered; lookup only, never iterated for outcomes except orders_of)

    std::map<Price, Level>&       side_map(Side s)       { return s == Side::Buy ? bids_ : asks_; }
    const std::map<Price, Level>& side_map(Side s) const { return s == Side::Buy ? bids_ : asks_; }
    std::map<Price, Level>::iterator best_level(Side consume_side);
};

} // namespace tp
