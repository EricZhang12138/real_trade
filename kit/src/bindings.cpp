// nanobind binding: exposes the M1 C++ core to Python and lets a plain Python
// object act as a tp::Agent via a forwarding adapter (no ownership gymnastics).
#include <nanobind/nanobind.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/pair.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/tuple.h>
#include <nanobind/stl/vector.h>

#include <chrono>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "tp/agent.hpp"
#include "tp/bots.hpp"
#include "tp/config.hpp"
#include "tp/engine.hpp"
#include "tp/l1_engine.hpp"
#include "tp/log.hpp"

namespace nb = nanobind;
using namespace tp;

namespace {

// Owns a reference to the Python strategy and forwards the engine's per-step
// callbacks to it. A per-step exception is caught and becomes "no action", so a
// buggy strategy degrades gracefully instead of crashing the match.
struct PyStrategyAgent : Agent {
    nb::object strat;
    double     budget_ms;
    long       slow_steps = 0;
    long       err_count = 0;
    std::int64_t cost_ns = -1;   // Phase C [D-C4]: last act's metered cost

    PyStrategyAgent(nb::object s, double b) : strat(std::move(s)), budget_ms(b) {}

    void on_match_start(const MatchConfig& c, AgentId id) override {
        if (nb::hasattr(strat, "_on_start")) strat.attr("_on_start")(c, id);
    }
    // L1 wake-ups: which of on_trade / on_fill / on_reject the strategy defines.
    unsigned wake_mask() override {
        return nb::hasattr(strat, "_wake_mask") ? nb::cast<unsigned>(strat.attr("_wake_mask")()) : 0u;
    }
    // The strategy (or its sandbox proxy) stashes the metered cost of each
    // callback as `_last_cost_ns`; -1 / absent = unmetered -> declared latency.
    std::int64_t last_compute_ns() override { return cost_ns; }
    Action act(const Observation& o, Rng& r) override {
        return guarded(o, [&] { return strat.attr("_act")(o, nb::cast(r, nb::rv_policy::reference)); });
    }
    Action on_wake(const Observation& o, const Wake& w, Rng& r) override {
        return guarded(o, [&] { return strat.attr("_wake")(o, w, nb::cast(r, nb::rv_policy::reference)); });
    }
    template <class Call>
    Action guarded(const Observation& o, Call&& call) {
        cost_ns = -1;
        try {
            const auto t0 = std::chrono::steady_clock::now();
            nb::object res = call();
            if (nb::hasattr(strat, "_last_cost_ns"))
                cost_ns = nb::cast<std::int64_t>(strat.attr("_last_cost_ns"));
            if (budget_ms > 0.0) {
                const double ms = std::chrono::duration<double, std::milli>(
                                      std::chrono::steady_clock::now() - t0).count();
                if (ms > budget_ms) ++slow_steps;
            }
            return nb::cast<Action>(res);
        } catch (const std::exception& e) {
            if (err_count < 5)
                std::fprintf(stderr, "[strategy error @ step %lld] %s\n",
                             static_cast<long long>(o.step), e.what());
            else if (err_count == 5)
                std::fprintf(stderr, "[further strategy errors suppressed]\n");
            ++err_count;
            return Action{};
        }
    }
    void on_match_end(const MatchResult& res) override {
        if (nb::hasattr(strat, "_on_end")) strat.attr("_on_end")(res);
    }
};

// The best price on one side of the book that is not only the player's own
// order. A strategy that quotes around obs.mid would otherwise chase itself.
std::optional<Price> others_best(const std::vector<LevelView>& levels, const Observation& o, Side side) {
    for (const LevelView& l : levels) {
        Qty mine = 0;
        for (const OpenOrder& x : o.own_orders)
            if (x.side == side && x.px == l.px) mine += x.qty_open;
        if (l.qty > mine) return l.px;
    }
    return std::nullopt;
}

// Every resting order on one side as (id, px, qty), best price first and then
// first in the queue first. Only at data level 3; None below it, so that code
// written for level 3 fails loudly at another level instead of seeing an empty
// book (docs/data-levels-design.md). A tuple of tuples, as in the arena's
// sandbox: a strategy that tries to sort or change it fails the same way in both.
nb::object order_list(const BookSnapshot& book, const std::vector<OrderView>& orders) {
    if (book.level < 3) return nb::none();
    nb::list l;
    for (const OrderView& o : orders) l.append(nb::make_tuple(o.id, o.px, o.qty));
    return nb::tuple(l);
}

MatchResult run_match(nb::object strategy, MatchConfig cfg, const std::string& out_path,
                      double budget_ms) {
    auto bots = make_house_agents(cfg);       // house bots: market maker, noise and informed traders
    bots.first.push_back(std::make_unique<PyStrategyAgent>(strategy, budget_ms));
    bots.second.push_back("you");

    const bool keep = !out_path.empty();
    Engine eng(std::move(cfg), std::move(bots.first), std::move(bots.second));
    MatchLog log(keep);
    MatchResult res = eng.run(&log);
    if (keep) {
        if (std::FILE* f = std::fopen(out_path.c_str(), "w")) {
            const std::string s = log.to_jsonl(eng.config(), "tp-engine-0.1.0", res);
            std::fwrite(s.data(), 1, s.size(), f);
            std::fclose(f);
        }
    }
    return res;
}

MatchResult run_match_players(nb::list strategies, nb::list names, MatchConfig cfg,
                              const std::string& out_path, double budget_ms) {
    auto bots = make_house_agents(cfg);        // house bots first; players seated after
    const std::size_t n = strategies.size();
    for (std::size_t i = 0; i < n; ++i) {
        bots.first.push_back(std::make_unique<PyStrategyAgent>(
            nb::cast<nb::object>(strategies[i]), budget_ms));
        bots.second.push_back(nb::cast<std::string>(names[i]));
    }
    const bool keep = !out_path.empty();
    Engine eng(std::move(cfg), std::move(bots.first), std::move(bots.second));
    MatchLog log(keep);
    MatchResult res = eng.run(&log);
    if (keep) {
        if (std::FILE* f = std::fopen(out_path.c_str(), "w")) {
            const std::string s = log.to_jsonl(eng.config(), "tp-engine-0.1.0", res);
            std::fwrite(s.data(), 1, s.size(), f);
            std::fclose(f);
        }
    }
    return res;
}

// Write the canonical log for a finished match, if an out path was given.
static void maybe_write_log(const std::string& out_path, bool keep, const MatchLog& log,
                            const MatchConfig& cfg, const MatchResult& res) {
    if (!keep) return;
    if (std::FILE* f = std::fopen(out_path.c_str(), "w")) {
        const std::string s = log.to_jsonl(cfg, "tp-engine-0.1.0", res);
        std::fwrite(s.data(), 1, s.size(), f);
        std::fclose(f);
    }
}

// --- Tier L1 (virtual-time, modeled latency) ---
// Same house roster + player seating as L0, but driven by L1Engine. Each player's
// declared compute latency (ns) is applied after the house bots (which keep the
// L1Config default); 0 means "use the default".
MatchResult run_l1_match(nb::object strategy, MatchConfig cfg, L1Config l1,
                         std::int64_t latency_ns, const std::string& out_path, double budget_ms) {
    auto bots = make_house_agents(cfg);
    const std::size_t house = bots.first.size();
    bots.first.push_back(std::make_unique<PyStrategyAgent>(strategy, budget_ms));
    bots.second.push_back("you");

    const bool keep = !out_path.empty();
    L1Engine eng(std::move(cfg), l1, std::move(bots.first), std::move(bots.second));
    if (latency_ns > 0) eng.set_latency(static_cast<AgentId>(house), latency_ns);
    MatchLog log(keep);
    MatchResult res = eng.run(&log);
    maybe_write_log(out_path, keep, log, eng.config(), res);
    return res;
}

MatchResult run_l1_match_players(nb::list strategies, nb::list names, nb::list latencies,
                                 MatchConfig cfg, L1Config l1,
                                 const std::string& out_path, double budget_ms) {
    auto bots = make_house_agents(cfg);
    const std::size_t house = bots.first.size();
    const std::size_t n = strategies.size();
    for (std::size_t i = 0; i < n; ++i) {
        bots.first.push_back(std::make_unique<PyStrategyAgent>(
            nb::cast<nb::object>(strategies[i]), budget_ms));
        bots.second.push_back(nb::cast<std::string>(names[i]));
    }
    const bool keep = !out_path.empty();
    L1Engine eng(std::move(cfg), l1, std::move(bots.first), std::move(bots.second));
    for (std::size_t i = 0; i < n && i < latencies.size(); ++i) {
        const std::int64_t lat = nb::cast<std::int64_t>(latencies[i]);
        if (lat > 0) eng.set_latency(static_cast<AgentId>(house + i), lat);
    }
    MatchLog log(keep);
    MatchResult res = eng.run(&log);
    maybe_write_log(out_path, keep, log, eng.config(), res);
    return res;
}

}  // namespace

NB_MODULE(_core, m) {
    // Integer enums, the same as the arena's sandbox gives a strategy, so code
    // behaves alike in both: Side.BUY == 0, .name and .value work, int(side) works.
    nb::enum_<Side>(m, "Side", nb::is_arithmetic())
        .value("BUY", Side::Buy)
        .value("SELL", Side::Sell);
    nb::enum_<OrderType>(m, "OrderType", nb::is_arithmetic())
        .value("LIMIT", OrderType::Limit)
        .value("MARKET", OrderType::Market);

    nb::class_<Rng>(m, "Rng")
        .def("below", &Rng::below, nb::arg("n"))
        .def("uniform", &Rng::uniform, nb::arg("lo"), nb::arg("hi"));

    // Trades are anonymous: a player sees the price, the size and which side
    // crossed, never who traded (with names, you would just follow the informed).
    nb::class_<Trade>(m, "Trade")
        // 1, 2, 3, ... counting trades only. It increases with time, which tells new
        // trades from ones already seen, and says nothing else: the core's own clock
        // (Trade::seq) also counts orders, and its gaps gave away orders that left no
        // other trace (docs/order-numbers-design.md).
        .def_ro("seq", &Trade::number)
        .def_ro("px", &Trade::px)
        .def_ro("qty", &Trade::qty)
        .def_ro("aggressor", &Trade::taker_side);    // BUY = a buyer took a resting ask

    nb::class_<OpenOrder>(m, "OpenOrder")
        .def_ro("id", &OpenOrder::id)
        .def_ro("side", &OpenOrder::side)
        .def_ro("px", &OpenOrder::px)
        .def_ro("qty_open", &OpenOrder::qty_open);

    nb::class_<Observation>(m, "Observation")
        .def_ro("step", &Observation::step)
        .def_ro("steps_remaining", &Observation::steps_remaining)
        .def_ro("position", &Observation::position)
        .def_ro("cash", &Observation::cash)
        .def_ro("recent_trades", &Observation::recent_trades)
        .def_ro("own_orders", &Observation::own_orders)
        .def_prop_ro("bids", [](const Observation& o) {
            std::vector<std::pair<Price, Qty>> v;
            v.reserve(o.book.bids.size());
            for (const auto& l : o.book.bids) v.emplace_back(l.px, l.qty);
            return v; })
        .def_prop_ro("asks", [](const Observation& o) {
            std::vector<std::pair<Price, Qty>> v;
            v.reserve(o.book.asks.size());
            for (const auto& l : o.book.asks) v.emplace_back(l.px, l.qty);
            return v; })
        .def_prop_ro("bid_orders", [](const Observation& o) { return order_list(o.book, o.book.bid_orders); })
        .def_prop_ro("ask_orders", [](const Observation& o) { return order_list(o.book, o.book.ask_orders); })
        .def_prop_ro("best_bid", [](const Observation& o) -> std::optional<Price> {
            if (o.book.bids.empty()) return std::nullopt;
            return o.book.bids.front().px; })
        .def_prop_ro("best_ask", [](const Observation& o) -> std::optional<Price> {
            if (o.book.asks.empty()) return std::nullopt;
            return o.book.asks.front().px; })
        .def_prop_ro("mid", [](const Observation& o) -> std::optional<Price> {
            if (o.book.bids.empty() || o.book.asks.empty()) return std::nullopt;
            return (o.book.bids.front().px + o.book.asks.front().px) / 2; })
        // The same three, ignoring the player's own resting orders.
        .def_prop_ro("others_bid", [](const Observation& o) { return others_best(o.book.bids, o, Side::Buy); })
        .def_prop_ro("others_ask", [](const Observation& o) { return others_best(o.book.asks, o, Side::Sell); })
        .def_prop_ro("others_mid", [](const Observation& o) -> std::optional<Price> {
            const auto b = others_best(o.book.bids, o, Side::Buy);
            const auto a = others_best(o.book.asks, o, Side::Sell);
            if (!b || !a) return std::nullopt;
            return (*b + *a) / 2; });

    nb::class_<Fill>(m, "Fill")
        .def_ro("order_id", &Fill::oid)
        .def_ro("side", &Fill::side)
        .def_ro("px", &Fill::px)
        .def_ro("qty", &Fill::qty);
    nb::class_<RejectRecord>(m, "Reject")
        .def_ro("reason", &RejectRecord::reason)    // 1 = position limit, 2 = invalid price/quantity
        .def_ro("side", &RejectRecord::side)
        .def_ro("px", &RejectRecord::px)
        .def_ro("qty", &RejectRecord::qty);
    nb::class_<Wake>(m, "Wake")
        .def_ro("trades", &Wake::trades)
        .def_ro("fills", &Wake::fills)
        .def_ro("rejects", &Wake::rejects);

    nb::class_<NewOrder>(m, "NewOrder")
        .def(nb::init<Side, OrderType, Price, Qty>(),
             nb::arg("side"), nb::arg("type"), nb::arg("px"), nb::arg("qty"))
        .def_rw("side", &NewOrder::side)
        .def_rw("type", &NewOrder::type)
        .def_rw("px", &NewOrder::px)
        .def_rw("qty", &NewOrder::qty);

    nb::class_<Action>(m, "Action")
        .def(nb::init<>())
        .def_rw("orders", &Action::orders)
        .def_rw("cancels", &Action::cancels);

    nb::class_<AgentOutcome>(m, "AgentOutcome")
        .def_ro("id", &AgentOutcome::id)
        .def_ro("name", &AgentOutcome::name)
        .def_ro("position", &AgentOutcome::position)
        .def_ro("cash", &AgentOutcome::cash)
        .def_ro("pnl", &AgentOutcome::pnl)
        .def_ro("rank", &AgentOutcome::rank)
        .def_ro("maker_volume", &AgentOutcome::maker_volume)
        .def_ro("spread_earned", &AgentOutcome::spread_earned);

    nb::class_<MatchResult>(m, "MatchResult")
        .def_ro("final_fair", &MatchResult::final_fair)
        .def_ro("total_volume", &MatchResult::total_volume)
        .def_ro("outcomes", &MatchResult::outcomes)
        .def_ro("log_hash", &MatchResult::log_hash);

    nb::class_<MatchConfig>(m, "MatchConfig")
        .def_rw("seed", &MatchConfig::seed)
        .def_rw("num_steps", &MatchConfig::num_steps)
        .def_rw("position_limit", &MatchConfig::position_limit)
        .def_rw("shock_sigma", &MatchConfig::shock_sigma)
        .def_rw("mu", &MatchConfig::mu)                        // the opening price
        .def_rw("recent_trades_k", &MatchConfig::recent_trades_k)
        .def_rw("data_level", &MatchConfig::data_level)        // what players see of the book: 1 top, 2 by price, 3 every order
        .def_rw("maker_fee_bps", &MatchConfig::maker_fee_bps)  // bps of notional; negative = maker rebate
        .def_rw("taker_fee_bps", &MatchConfig::taker_fee_bps)  // bps of notional charged to the aggressor
        .def_prop_ro("num_bots", [](const MatchConfig& c) {
            return static_cast<int>(c.bots.size()); });

    nb::class_<L1Config>(m, "L1Config")
        .def(nb::init<>())
        .def_rw("tick_interval_ns", &L1Config::tick_interval_ns)
        .def_rw("feed_latency_ns", &L1Config::feed_latency_ns)
        .def_rw("default_compute_latency_ns", &L1Config::default_compute_latency_ns)
        .def_rw("max_wakes_per_tick", &L1Config::max_wakes_per_tick);

    m.def("default_config", &default_config, nb::arg("seed"));
    // The seed of one participant's own random stream. This, not the match
    // seed, is what a sandboxed strategy is given: the match seed would let it
    // work out the hidden fair price.
    m.def("agent_rng_seed", [](std::uint64_t seed, std::uint64_t agent_id) { return agent_seed(seed, agent_id); },
          nb::arg("seed"), nb::arg("agent_id"));
    m.def("run_match", &run_match, nb::arg("strategy"), nb::arg("config"),
          nb::arg("out_path") = std::string(), nb::arg("budget_ms") = 0.0);
    m.def("run_match_players", &run_match_players, nb::arg("strategies"), nb::arg("names"),
          nb::arg("config"), nb::arg("out_path") = std::string(), nb::arg("budget_ms") = 0.0);

    // Tier L1 (virtual-time). latency_ns / latencies are per-player declared
    // compute latency; 0 = use the L1Config default.
    m.def("run_l1_match", &run_l1_match, nb::arg("strategy"), nb::arg("config"), nb::arg("l1"),
          nb::arg("latency_ns") = 0, nb::arg("out_path") = std::string(), nb::arg("budget_ms") = 0.0);
    m.def("run_l1_match_players", &run_l1_match_players, nb::arg("strategies"), nb::arg("names"),
          nb::arg("latencies"), nb::arg("config"), nb::arg("l1"),
          nb::arg("out_path") = std::string(), nb::arg("budget_ms") = 0.0);
}
