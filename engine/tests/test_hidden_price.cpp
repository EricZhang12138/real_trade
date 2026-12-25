// Nobody is told the fair price (docs/hidden-price-design.md). These tests pin
// the pieces that make that work: the price really is nowhere a player can see
// it, the informed house traders carry it into the book, and the match seed
// (which gives the price away) cannot be recovered from what a player is given.
#include "tp_test.hpp"
#include "tp/bots.hpp"
#include "tp/engine.hpp"
#include "tp/l1_engine.hpp"
#include "tp/l2a_sdk.hpp"
#include "tp/log.hpp"
#include "tp/market.hpp"
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>
using namespace tp;

// If someone puts a price back into what players are sent, this stops compiling.
template <class T> concept HasSignal = requires(T x) { x.signal; };
template <class T> concept HasFair = requires(T x) { x.fair; };
static_assert(!HasSignal<Observation> && !HasFair<Observation>);
static_assert(!HasFair<TickMd>);
// Nor may anything that shows the book say whose an order is: with names, a
// player would just copy the informed traders (docs/data-levels-design.md).
template <class T> concept HasOwner = requires(T x) { x.owner; } || requires(T x) { x.agent; } ||
                                      requires(T x) { x.buyer; } || requires(T x) { x.seller; };
static_assert(HasOwner<Order> && HasOwner<Trade> && HasOwner<SeqMsg>);   // it does see one: the engine's own records, never sent as they are
static_assert(!HasOwner<OrderView> && !HasOwner<BookSnapshot> && !HasOwner<BookChange>);
static_assert(!HasOwner<LevelMd> && !HasOwner<OrderMd> && !HasOwner<TradeMd>);
static_assert(!HasFair<LevelMd> && !HasFair<OrderMd> && !HasFair<OrderView>);

namespace {

struct LoggedTrade { Price px; Qty qty; AgentId buyer, seller; };
struct LoggedStep {
    Price fair = 0;
    bool  two_sided = false;
    Price mid = 0;
    int   rejects = 0;
    std::vector<LoggedTrade> trades;
};

// Reads the L0 step records back out of a canonical log.
std::vector<LoggedStep> parse_l0(const std::string& log) {
    std::vector<LoggedStep> out;
    std::size_t pos = log.find('\n');                       // skip the header line
    while (pos != std::string::npos && pos + 1 < log.size()) {
        const std::size_t end = log.find('\n', pos + 1);
        const std::string line = log.substr(pos + 1, end - pos - 1);
        pos = end;
        if (line.rfind("{\"t\":", 0) != 0) continue;        // the result record
        const auto num = [&](std::size_t at) { return std::atoll(line.c_str() + at); };
        LoggedStep s;
        s.fair = num(line.find("\"fair\":") + 7);
        const std::size_t b = line.find("\"b\":[") + 5, a = line.find("\"a\":[") + 5;
        const std::size_t x = line.find("\"x\":[") + 5, r = line.find("\"r\":[") + 5;
        if (line[b] == '[' && line[a] == '[') {
            s.two_sided = true;
            s.mid = (num(b + 1) + num(a + 1)) / 2;
        }
        for (std::size_t i = x; line[i] == '['; ) {         // [seq,px,qty,buyer,seller]
            long long v[5];
            std::size_t p = i + 1;
            for (int k = 0; k < 5; ++k) { v[k] = num(p); p = line.find_first_of(",]", p) + 1; }
            s.trades.push_back({v[1], v[2], static_cast<AgentId>(v[3]), static_cast<AgentId>(v[4])});
            i = (line[p] == ',') ? p + 1 : p;
        }
        for (std::size_t i = r; line[i] == '['; i = line.find(']', i) + 2) ++s.rejects;
        out.push_back(std::move(s));
    }
    return out;
}

std::vector<LoggedStep> run_house(MatchConfig c, MatchResult* res = nullptr) {
    auto h = make_house_agents(c);
    Engine eng(c, std::move(h.first), std::move(h.second));
    MatchLog log(true);
    const MatchResult r = eng.run(&log);
    if (res) *res = r;
    return parse_l0(log.to_jsonl(c, "test", r));
}

// How far the middle of the book is from the hidden fair price, on average.
double mean_gap(const std::vector<LoggedStep>& steps) {
    double sum = 0; int n = 0;
    for (const LoggedStep& s : steps)
        if (s.two_sided) { sum += static_cast<double>(s.mid > s.fair ? s.mid - s.fair : s.fair - s.mid); ++n; }
    return n ? sum / n : 1e9;
}

bool is_kind(const MatchConfig& c, AgentId a, BotSpec::Kind k) {
    return a >= 0 && static_cast<std::size_t>(a) < c.bots.size() && c.bots[static_cast<std::size_t>(a)].kind == k;
}

// Replays a fixed action per step.
class Scripted : public Agent {
public:
    Scripted(std::vector<Action> s, Qty own_limit = 0) : s_(std::move(s)), own_limit_(own_limit) {}
    Action act(const Observation& o, Rng&) override {
        const auto i = static_cast<std::size_t>(o.step);
        return i < s_.size() ? s_[i] : Action{};
    }
    Qty position_limit() const override { return own_limit_; }
private:
    std::vector<Action> s_;
    Qty own_limit_;
};

MatchConfig flat_cfg(std::int64_t steps) {
    MatchConfig c;
    c.seed = 1; c.num_steps = steps;
    c.shock_sigma = 0;                             // fair pinned at mu
    c.mu = 10000; c.fmin = 0; c.fmax = 1000000;
    c.position_limit = 100;
    return c;
}

Action one(Side s, OrderType t, Price px, Qty q) { Action a; a.orders.push_back(NewOrder{s, t, px, q}); return a; }

} // namespace

// ---- the seed must not leak ----

TEST_CASE("siphash24 matches the published SipHash-2-4 test vector") {
    // Key 00..0f, message 00..07 (reference implementation, vector 8).
    CHECK(siphash24(0x0706050403020100ULL, 0x0F0E0D0C0B0A0908ULL, 0x0706050403020100ULL) ==
          0x93F5F5799A932462ULL);
}

TEST_CASE("a participant's random seed is fixed by (match seed, seat) and is not the old reversible mix") {
    CHECK(agent_seed(42, 0) == agent_seed(42, 0));
    CHECK(agent_seed(42, 0) != agent_seed(42, 1));
    CHECK(agent_seed(42, 0) != agent_seed(43, 0));
    // make_stream(seed, "agent", id) XORs the seed with public constants, so one
    // XOR undoes it. A sandboxed strategy is handed agent_seed instead.
    Rng leaky = make_stream(42, "agent", 3), safe = agent_stream(42, 3);
    CHECK(leaky.next() != safe.next());
}

// ---- informed bots follow the price from the seed ----

TEST_CASE("FairFollower walks exactly the fair path the engine uses") {
    auto c = default_config(31);
    c.num_steps = 400;
    L1Engine eng(c, L1Config{}, {}, {});
    eng.run();
    const std::vector<Price>& trace = eng.fair_trace();
    REQUIRE(trace.size() == 400);

    FairFollower by_index(c), in_order(c), skipping(c);
    for (std::int64_t k = 0; k < 400; ++k) {
        CHECK(by_index.at(k) == trace[static_cast<std::size_t>(k)]);
        CHECK(by_index.at(k) == trace[static_cast<std::size_t>(k)]);   // asking twice does not move it
        CHECK(in_order.next() == trace[static_cast<std::size_t>(k)]);
    }
    CHECK(skipping.at(250) == trace[250]);                              // a bot that missed ticks catches up
    CHECK(FairFollower(default_config(32)).at(100) != trace[100]);      // another seed, another path
}

// ---- the default market ----

TEST_CASE("the book follows the hidden price, and the informed traders are what keeps it close") {
    double with = 0, without = 0;
    for (std::uint64_t seed = 1; seed <= 5; ++seed) {
        MatchConfig c = default_config(seed);
        c.num_steps = 2000;
        with += mean_gap(run_house(c));
        std::erase_if(c.bots, [](const BotSpec& b) { return b.kind == BotSpec::Kind::Informed; });
        without += mean_gap(run_house(c));
    }
    with /= 5; without /= 5;
    // Without them only the noise traders' collar holds the book near the price, loosely.
    std::printf("    [hidden price] mid is off fair by %.0f ticks on average; %.0f with no informed traders\n",
                with, without);
    CHECK(with < 60);
    CHECK(without > 3 * with);
}

TEST_CASE("noise traders refuse a silly price") {
    // A sell order at 1,000,000 and a buy order at 1, with nothing else in the
    // book: before the collar, the noise traders' market orders hit them.
    class Stubs : public Agent {
    public:
        Action act(const Observation& o, Rng&) override {
            Action a;
            if (o.own_orders.empty())
                a.orders = {{Side::Sell, OrderType::Limit, 1'000'000, 5}, {Side::Buy, OrderType::Limit, 1, 5}};
            return a;
        }
    };
    MatchConfig c = default_config(9);
    c.num_steps = 300;
    std::erase_if(c.bots, [](const BotSpec& b) { return b.kind != BotSpec::Kind::Noise; });
    auto h = make_house_agents(c);
    h.first.push_back(std::make_unique<Stubs>());
    h.second.push_back("stubs");
    const AgentId me = static_cast<AgentId>(c.bots.size());
    Engine eng(c, std::move(h.first), std::move(h.second));
    const MatchResult r = eng.run();
    CHECK(r.total_volume == 0);
    CHECK(eng.state(me).position == 0);
    CHECK(eng.state(me).cash == 0);
}

TEST_CASE("informed traders never trade at a bad price, and they are the ones who profit") {
    Cash informed = 0, noise = 0;
    int fills = 0;
    for (std::uint64_t seed = 11; seed <= 15; ++seed) {
        MatchConfig c = default_config(seed);
        c.num_steps = 2000;
        MatchResult res;
        for (const LoggedStep& s : run_house(c, &res))
            for (const LoggedTrade& t : s.trades) {
                if (is_kind(c, t.buyer, BotSpec::Kind::Informed)) {
                    CHECK(t.px + c.bots[static_cast<std::size_t>(t.buyer)].edge <= s.fair);
                    ++fills;
                }
                if (is_kind(c, t.seller, BotSpec::Kind::Informed)) {
                    CHECK(t.px - c.bots[static_cast<std::size_t>(t.seller)].edge >= s.fair);
                    ++fills;
                }
            }
        for (const AgentOutcome& o : res.outcomes) {
            if (is_kind(c, o.id, BotSpec::Kind::Informed)) informed += o.pnl;
            if (is_kind(c, o.id, BotSpec::Kind::Noise)) noise += o.pnl;
        }
    }
    std::printf("    [hidden price] informed traders: %d fills, %lld per match; noise traders: %lld per match\n",
                fills, static_cast<long long>(informed / 5), static_cast<long long>(noise / 5));
    CHECK(fills > 2000);
    CHECK(informed > 0);
    CHECK(noise < 0);
}

TEST_CASE("house bots never have an order refused, and noise traders stay near flat") {
    MatchConfig c = default_config(77);
    c.num_steps = 3000;
    MatchResult res;
    int rejects = 0;
    for (const LoggedStep& s : run_house(c, &res)) rejects += s.rejects;
    CHECK(rejects == 0);
    for (const AgentOutcome& o : res.outcomes)
        if (is_kind(c, o.id, BotSpec::Kind::Noise)) {
            CHECK(o.position <= c.position_limit / 2);
            CHECK(o.position >= -c.position_limit / 2);
        }
}

TEST_CASE("the house market maker is not told the price: it only moves when it trades") {
    // Nobody trades with it, so its quotes must not follow the fair price.
    MatchConfig c = default_config(5);
    c.num_steps = 500;
    std::erase_if(c.bots, [](const BotSpec& b) { return b.kind != BotSpec::Kind::Quoter; });
    const std::vector<LoggedStep> steps = run_house(c);
    REQUIRE(steps.size() == 500);
    Price lo = steps[0].fair, hi = steps[0].fair;
    for (std::size_t i = 1; i < steps.size(); ++i) {       // record i shows the book after step i
        CHECK(steps[i].two_sided);
        CHECK(steps[i].mid == c.mu);
        lo = std::min(lo, steps[i].fair); hi = std::max(hi, steps[i].fair);
    }
    CHECK(hi - lo > 100);                                   // while the fair price did move
}

// ---- the pieces the bots are built from ----

TEST_CASE("an Ioc order takes what is at its price or better and never rests") {
    std::vector<std::unique_ptr<Agent>> ags;
    ags.push_back(std::make_unique<Scripted>(std::vector<Action>{{}, one(Side::Buy, OrderType::Ioc, 100, 10)}));
    Action two; two.orders = {{Side::Sell, OrderType::Limit, 100, 4}, {Side::Sell, OrderType::Limit, 101, 4}};
    ags.push_back(std::make_unique<Scripted>(std::vector<Action>{two}));
    Engine eng(flat_cfg(3), std::move(ags), {"taker", "maker"});
    eng.run();
    CHECK(eng.state(0).position == 4);                      // the 4 at 100; not the 4 at 101
    CHECK(eng.state(0).open_buy == 0);
    const BookSnapshot s = eng.book().snapshot();
    CHECK(s.bids.empty());                                  // the unfilled 6 did not rest
    REQUIRE(s.asks.size() == 1);
    CHECK(s.asks[0].px == 101);
}

TEST_CASE("a trade records which side was the aggressor") {
    MatchCore core(flat_cfg(1));
    core.init_agents(2);
    std::vector<Trade> tr;
    std::vector<RejectRecord> rj;
    core.apply(SeqMsg{0, 0, 1, false, NewOrder{Side::Sell, OrderType::Limit, 100, 5}, 0}, tr, rj);
    core.apply(SeqMsg{0, 1, 1, false, NewOrder{Side::Buy,  OrderType::Limit,  90, 5}, 0}, tr, rj);
    core.apply(SeqMsg{0, 2, 0, false, NewOrder{Side::Buy,  OrderType::Market,  0, 2}, 0}, tr, rj);
    core.apply(SeqMsg{0, 3, 0, false, NewOrder{Side::Sell, OrderType::Market,  0, 3}, 0}, tr, rj);
    REQUIRE(tr.size() == 2);
    CHECK(tr[0].taker_side == Side::Buy);
    CHECK(tr[1].taker_side == Side::Sell);
}

TEST_CASE("a house bot may have its own position limit; everyone else keeps the match's") {
    std::vector<std::unique_ptr<Agent>> ags;
    ags.push_back(std::make_unique<Scripted>(std::vector<Action>{one(Side::Buy, OrderType::Limit, 90, 500)}, 1000));
    ags.push_back(std::make_unique<Scripted>(std::vector<Action>{one(Side::Buy, OrderType::Limit, 80, 500)}));
    Engine eng(flat_cfg(2), std::move(ags), {"house", "player"});
    eng.run();
    CHECK(eng.state(0).open_buy == 500);                    // allowed: its own limit is 1000
    CHECK(eng.state(1).open_buy == 0);                      // refused: the match limit is 100
}
