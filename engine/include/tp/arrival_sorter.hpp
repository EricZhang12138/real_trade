#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>
#include "tp/l2_match.hpp"

namespace tp {

// Puts messages read from many sockets back into the order they arrived.
//
// The network stack records when each message arrived, but we read the sockets
// one after another, so a later message can be read first. The fix needs no
// guessing: note the time before a pass over all sockets. Once the pass is done,
// everything that arrived before that time has been read, so it can be released
// in arrival order. Anything newer waits for the next pass.
class ArrivalSorter {
public:
    void add(std::int64_t arrived, const Arrival& x) {
        if (arrived < released_) ++late_;
        held_.push_back(Held{arrived, next_++, x});
    }

    // Hand over everything that arrived up to `up_to`, oldest first. Equal times
    // keep the order they were added in.
    template <class F>
    void release(std::int64_t up_to, F&& out) {
        if (held_.empty()) return;
        std::sort(held_.begin(), held_.end(), [](const Held& a, const Held& b) {
            return a.arrived != b.arrived ? a.arrived < b.arrived : a.n < b.n;
        });
        std::size_t i = 0;
        for (; i < held_.size() && held_[i].arrived <= up_to; ++i) {
            released_ = std::max(released_, held_[i].arrived);
            out(held_[i].arrived, held_[i].x);
        }
        held_.erase(held_.begin(), held_.begin() + static_cast<std::ptrdiff_t>(i));
    }

    // Messages read after something newer had already been released.
    std::uint64_t late() const { return late_; }
    std::size_t   held() const { return held_.size(); }

private:
    struct Held { std::int64_t arrived; std::uint64_t n; Arrival x; };
    std::vector<Held> held_;
    std::uint64_t     next_ = 0;
    std::uint64_t     late_ = 0;
    std::int64_t      released_ = INT64_MIN;
};

} // namespace tp
