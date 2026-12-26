// A player's bot as a program: their file and our main
// (docs/l2a-fence-design.md, D-F10). The file a player hands in defines
// `class Bot : public tp::L2aBot`; it is named by TP_BOT_SOURCE. The league
// builds every hand-in from this file (tools/l2a_host.py), and CMake builds
// our own example the same way.
#include "tp/l2a_bot_main.hpp"

#include TP_BOT_SOURCE

TP_L2A_BOT_MAIN(Bot)
