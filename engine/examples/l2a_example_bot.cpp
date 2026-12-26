// An example of what a player hands in for the L2a league: one bot class and
// one line. We compile it with our own main (tp/l2a_bot_main.hpp) and start it
// inside the fence. It is told nothing but the feed and the answers to its own
// orders: not the price, not its seat, not the match's settings.
//
// This one makes a market: a bid and an ask around the middle of the book as
// it last saw it, leaning against what it holds. It is the bot `l2_market` has
// as its example player.

#include <vector>

#include "tp/l2a_bot_main.hpp"

class ExampleBot : public tp::L2aBot {
protected:
    void on_accept(tp::OrderId oid, std::uint64_t) override { live_.push_back(oid); }
    void on_fill(const tp::FillMd& f) override { pos_ += f.side == tp::Side::Buy ? f.qty : -f.qty; }
    void on_tick(const tp::TickMd& t) override {
        if (t.bid_px > 0 && t.ask_px > 0) mid_ = (t.bid_px + t.ask_px) / 2;
        if (mid_ == 0) return;                              // an empty book: nothing to go by yet
        for (tp::OrderId id : live_) send_cancel(id);
        live_.clear();
        const tp::Price lean = pos_ / kLeanPer;             // long: quote lower, to sell
        if (pos_ < kMost) send_limit(tp::Side::Buy, mid_ - kEdge - lean, kSize);
        if (pos_ > -kMost) send_limit(tp::Side::Sell, mid_ + kEdge - lean, kSize);
    }

private:
    static constexpr tp::Price kEdge = 25;
    static constexpr tp::Qty   kSize = 5, kMost = 60, kLeanPer = 4;
    tp::Price mid_ = 0;
    tp::Qty   pos_ = 0;
    std::vector<tp::OrderId> live_;
};

TP_L2A_BOT_MAIN(ExampleBot)
