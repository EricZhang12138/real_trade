#include "tp_test.hpp"
#include "tp/market.hpp"
using namespace tp;

TEST_CASE("fair price stays within the band under large shocks") {
    MatchConfig c;
    c.mu = 10000; c.fmin = 9000; c.fmax = 11000;
    c.shock_sigma = 500; c.kappa_num = 1; c.kappa_den = 100;
    Market m(c, make_stream(1, "market"));
    for (int i = 0; i < 100000; ++i) {
        Price f = m.advance();
        CHECK(f >= 9000);
        CHECK(f <= 11000);
    }
}

TEST_CASE("mean reversion pulls toward mu with no shock") {
    MatchConfig c;
    c.mu = 10000; c.fmin = 0; c.fmax = 20000;
    c.shock_sigma = 0; c.kappa_num = 1; c.kappa_den = 10;
    Market m(c, make_stream(1, "market"));
    m.set_fair(5000);                       // start well below mu
    Price prev = 5000;
    for (int i = 0; i < 200; ++i) {
        Price f = m.advance();
        CHECK(f >= prev);                   // monotone up, no overshoot
        CHECK(f <= 10000);
        prev = f;
    }
    CHECK(prev > 9000);                     // converged close to mu
}

TEST_CASE("fair path is reproducible from the seed") {
    MatchConfig c;
    Market a(c, make_stream(99, "market"));
    Market b(c, make_stream(99, "market"));
    for (int i = 0; i < 1000; ++i) CHECK(a.advance() == b.advance());
}
