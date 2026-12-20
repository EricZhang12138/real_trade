#include "tp_test.hpp"
#include "tp/book.hpp"
using namespace tp;

static Order lim(OrderId id, AgentId owner, Side s, Price px, Qty q, Seq seq) {
    Order o; o.id = id; o.owner = owner; o.side = s; o.type = OrderType::Limit;
    o.px = px; o.qty_open = q; o.seq = seq; return o;
}

TEST_CASE("snapshot aggregates levels and orders them best-first") {
    OrderBook b;
    b.post(lim(1, 0, Side::Buy, 100, 5, 1));
    b.post(lim(2, 0, Side::Buy, 100, 3, 2));
    b.post(lim(3, 0, Side::Buy,  99, 4, 3));
    b.post(lim(4, 1, Side::Sell, 101, 2, 4));
    b.post(lim(5, 1, Side::Sell, 102, 7, 5));
    auto s = b.snapshot();
    REQUIRE(s.bids.size() == 2);
    CHECK(s.bids[0].px == 100); CHECK(s.bids[0].qty == 8);   // aggregated
    CHECK(s.bids[1].px == 99);  CHECK(s.bids[1].qty == 4);
    REQUIRE(s.asks.size() == 2);
    CHECK(s.asks[0].px == 101); CHECK(s.asks[0].qty == 2);
    CHECK(s.asks[1].px == 102);
}

TEST_CASE("best accessors pick the correct side extremes") {
    OrderBook b;
    b.post(lim(1, 0, Side::Buy, 100, 5, 1));
    b.post(lim(2, 0, Side::Buy, 101, 5, 2));   // better bid
    b.post(lim(3, 1, Side::Sell, 105, 5, 3));
    b.post(lim(4, 1, Side::Sell, 104, 5, 4));  // better ask
    CHECK(b.has_orders(Side::Buy));
    CHECK(b.has_orders(Side::Sell));
    CHECK(b.best_price(Side::Buy)  == 101);    // highest bid
    CHECK(b.best_price(Side::Sell) == 104);    // lowest ask
}

TEST_CASE("cancel respects ownership and removes the order") {
    OrderBook b;
    b.post(lim(1, 7, Side::Buy, 100, 5, 1));
    CHECK(!b.cancel(1, 8).has_value());        // wrong owner -> no-op
    CHECK(b.snapshot().bids.size() == 1);
    auto r = b.cancel(1, 7);                   // correct owner
    REQUIRE(r.has_value());
    CHECK(r->qty_open == 5);
    CHECK(b.snapshot().bids.empty());
    CHECK(!b.cancel(1, 7).has_value());        // already gone
}

TEST_CASE("orders_of returns an owner's orders deterministically by id") {
    OrderBook b;
    b.post(lim(3, 5, Side::Buy, 100, 1, 1));
    b.post(lim(1, 5, Side::Sell, 105, 1, 2));
    b.post(lim(2, 6, Side::Buy,  99, 1, 3));
    auto v = b.orders_of(5);
    REQUIRE(v.size() == 2);
    CHECK(v[0].id == 1);                       // ordered index -> ascending id
    CHECK(v[1].id == 3);
}
