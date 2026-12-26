#pragma once
#include <cstddef>
#include <string>
#include <vector>

#include <sys/types.h>

#include "tp/l2a_engine.hpp"

// Starting a bot as a program of its own, inside the fence
// (docs/l2a-fence-design.md, part 2).
//
// A player's bot is never a thread of the match program, and never only a fork
// of it: a thread shares our memory and a fork starts as a copy of it, the
// match seed included. It is started fresh, from one file, and finds the feed
// on handle 3 and its own region on handle 4 (tp/l2a_bot_main.hpp).
//
// The fence is Linux only. bubblewrap gives the bot its own view of users,
// processes, the network and files, in which the only file is the bot itself.
// Before the bot's first instruction it puts on a list of the system calls a
// bot may make; any other call ends the bot. The bot is pinned to one core
// before it starts and the list has no call to change that, nor one to start a
// thread. It has no environment and no handle but the ones named here.

namespace tp {

struct L2aLaunch {
    std::string program;               // the bot: one file. Inside the fence it must be statically linked.
    std::vector<std::string> args;     // for our own test programs. A player's bot gets none.
    L2aHandles handles;                // become its handles 3 and 4
    int  extra = -1;                   // becomes its handle 5: for our own bots (the race bots are told the
                                       // seed through it). A player's bot gets none.
    int  core = -1;                    // pin it here before it starts (-1 = not pinned)
    std::size_t memory_bytes = 0;      // how much address space it may use beyond the two regions (0 = no cap)
    bool fence = true;
};

// Whether this machine can build the fence: Linux, bubblewrap installed, and
// allowed to make namespaces without being root.
bool l2a_fence_available();

// Starts the bot. Returns the id of the program to wait for and, to stop the
// bot, to kill: the bot itself, or the bubblewrap that holds it. -1: it could
// not be started (with `fence` set and no fence on this machine, always).
// Call it before the calling program starts threads.
pid_t l2a_launch(const L2aLaunch& how);

// The numbers of the system calls a fenced bot may make, for the test that
// pins them: a call added here by mistake is a hole in the fence that no
// attempt in the probe would find. Empty where there is no fence.
std::vector<int> l2a_fence_allowed_calls();

// Other programs of the same user can no longer read this program's memory or
// open its handles through /proc (Linux; nothing elsewhere). The match program
// calls it before it draws the seed (D-F15).
void l2a_hide_this_program();

} // namespace tp
