// What a player hands in for the L2a league: one file that defines `class Bot`.
// We compile it with our own main and start it inside the fence. The bot is
// told nothing but the feed and the answers to its own orders: not the price,
// not its seat, not the match's settings. It is one thread, it has no files
// and no network, and what it prints goes nowhere.
//
// This one makes a market: a bid and an ask around the middle of everyone
// else's quotes, leaning against what it holds. It rests when the feed is
// quiet; a bot racing for the front of the queue would not.
#include <algorithm>
#include <chrono>
#include <thread>
#include <vector>

#include "tp/l2a_sdk.hpp"

class Bot : public tp::L2aBot {
protected:
    void on_tick(const tp::TickMd& t) override {
        // The top of the book includes its own quotes. Take the middle only
        // when someone else is at the top on both sides.
        const bool own_bid = t.bid_px == bid_px_ && bid_px_ != 0;
        const bool own_ask = t.ask_px == ask_px_ && ask_px_ != 0;
        if (t.bid_px > 0 && t.ask_px > 0 && !own_bid && !own_ask) mid_ = (t.bid_px + t.ask_px) / 2;
        for (tp::OrderId id : live_) send_cancel(id);
        live_.clear();
        const tp::Price ref = mid_ - kSkew * pos_;
        bid_px_ = ref - kHalfSpread;
        ask_px_ = ref + kHalfSpread;
        send_limit(tp::Side::Buy, bid_px_, kSize);
        send_limit(tp::Side::Sell, ask_px_, kSize);
    }
    void on_accept(tp::OrderId oid, std::uint64_t) override { live_.push_back(oid); }
    void on_canceled(std::int64_t, tp::OrderId oid) override {
        live_.erase(std::remove(live_.begin(), live_.end(), oid), live_.end());
    }
    void on_fill(const tp::FillMd& f) override { pos_ += f.side == tp::Side::Buy ? f.qty : -f.qty; }
    void on_idle() override { std::this_thread::sleep_for(std::chrono::microseconds(20)); }

private:
    static constexpr tp::Price kHalfSpread = 25, kSkew = 4;
    static constexpr tp::Qty   kSize = 5;
    tp::Price mid_ = 10'000;                 // where every match opens
    tp::Qty   pos_ = 0;
    tp::Price bid_px_ = 0, ask_px_ = 0;
    std::vector<tp::OrderId> live_;
};

// another
