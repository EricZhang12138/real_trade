#pragma once
#include <cstdint>

#include "tp/l2a_sdk.hpp"

// A bot as a program of its own: the player's bot class, and our main
// (docs/l2a-fence-design.md, D-F10). The program is started by tp::l2a_launch
// with the feed on handle 3 and the bot's own region on handle 4. It is told
// nothing else: not its seat, not the match's settings, not the seed.
//
//     class MyBot : public tp::L2aBot { ... };
//     TP_L2A_BOT_MAIN(MyBot)

namespace tp {

// Joins the match and runs the bot until the match is over. 0: it was told the
// match ended. 2: it could not join. 3: the feed went quiet for `idle_timeout_ns`
// (the match program died).
template <class Bot>
int l2a_run_bot(Bot& bot, std::int64_t idle_timeout_ns = 30'000'000'000LL) {
    if (!bot.connect(L2aHandles{kBotFeedFd, kBotOwnFd}, -1)) return 2;
    return bot.run(idle_timeout_ns) ? 0 : 3;
}

} // namespace tp

#define TP_L2A_BOT_MAIN(BotClass)        \
    int main() {                         \
        BotClass bot;                    \
        return tp::l2a_run_bot(bot);     \
    }
