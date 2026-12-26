// The three bots of the race (apps/l2a_race.cpp), as a program of its own: the
// harness starts it three times, inside the fence or not, and tells each one
// what it is through handle 5.

#include <algorithm>
#include <vector>

#include <unistd.h>

#include "l2a_race_bot.hpp"
#include "tp/l2a_bot_main.hpp"
#include "tp/market.hpp"

namespace {

// Re-quotes fair +/- 1 on every tick, `delay_ns` late — the stale-quote bait.
class Quoter : public tp::L2aBot {
public:
    Quoter(const tp::MatchConfig& cfg, std::int64_t delay_ns) : fair_(cfg), delay_(delay_ns) {}

protected:
    void on_accept(tp::OrderId oid, std::uint64_t) override { live_.push_back(oid); }
    void on_canceled(std::int64_t, tp::OrderId oid) override {   // STP dropped it
        live_.erase(std::remove(live_.begin(), live_.end(), oid), live_.end());
    }
    void on_tick(const tp::TickMd&) override {
        const tp::Price fair = fair_.next();
        if (delay_ > 0) busy_wait_ns(delay_);
        for (tp::OrderId id : live_) send_cancel(id);
        live_.clear();
        send_limit(tp::Side::Buy, fair - 1, 1);
        send_limit(tp::Side::Sell, fair + 1, 1);
    }

private:
    tp::FairFollower fair_;
    std::int64_t delay_;
    std::vector<tp::OrderId> live_;
};

// Fires a market order at whichever resting side the fresh fair has crossed.
class Sniper : public tp::L2aBot {
public:
    Sniper(const tp::MatchConfig& cfg, std::int64_t delay_ns) : fair_(cfg), delay_(delay_ns) {}

protected:
    void on_tick(const tp::TickMd& t) override {
        const tp::Price fair = fair_.next();
        if (delay_ > 0) busy_wait_ns(delay_);
        // The tag carries the true send time, so the report can check that the
        // engine kept the order in which the snipers really fired.
        const auto now = static_cast<std::uint64_t>(clk_.now_ns());
        if (t.ask_px > 0 && t.ask_px < fair) send_market(tp::Side::Buy, t.ask_qty, now);
        if (t.bid_px > 0 && t.bid_px > fair) send_market(tp::Side::Sell, t.bid_qty, now);
    }

private:
    tp::FairFollower fair_;
    std::int64_t delay_;
    tp::HwClock  clk_;
};

} // namespace

int main() {
    RaceBotSetup s;
    if (::read(tp::kBotExtraFd, &s, sizeof s) != static_cast<ssize_t>(sizeof s)) return 4;
    const tp::MatchConfig cfg = race_config(s.seed, s.data_level);
    if (s.sniper) {
        Sniper bot(cfg, s.delay_ns);
        return tp::l2a_run_bot(bot);
    }
    Quoter bot(cfg, s.delay_ns);
    return tp::l2a_run_bot(bot);
}
