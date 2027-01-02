# tp-engine — Trading Playground core simulator (Milestone 1)

A deterministic, seeded matching engine + market simulation + house bots in C++20.
Design: [`../docs/core-simulator-design.md`](../docs/core-simulator-design.md). Nobody is told the fair
price: [`../docs/hidden-price-design.md`](../docs/hidden-price-design.md).

**M1 goal:** a match replays identically from its seed and the engine tests pass. ✅

## Build & test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/tp_tests                       # or: ctest --test-dir build --verbose
```

The real-time tests (L2a, L2b) run live matches on a clock. On a crowded machine some of their lines print
`[too busy] ... not judged` instead of failing: [`../docs/realtime-tests-design.md`](../docs/realtime-tests-design.md).
To crowd a machine on purpose use `tools/under_load.sh`, whose loops end by themselves, and never loops started by
hand.

## Run a match

```sh
./build/run_match --seed 42 --steps 2000 --out match.jsonl
```

Prints final standings + the `log_hash` (the replay fingerprint). With `--out`, writes
the canonical integers-only JSONL log (header + one record per step), which doubles as
the research dataset.

## Layout

| Path | What |
| --- | --- |
| `include/tp/types.hpp` | domain types + fixed-point helpers (`round_div`, `clamp_i`) |
| `include/tp/rng.hpp` | xoshiro256\*\* PRNG, named sub-streams, integer noise |
| `include/tp/market.hpp` | the hidden fair price (a random walk in a band) + `FairFollower`, how informed bots know it |
| `include/tp/book.hpp` · `src/book.cpp` | price-time-priority order book, and its three views: top, by price, every order ([data levels](../docs/data-levels-design.md)) |
| `include/tp/engine.hpp` · `src/engine.cpp` | step loop, matching, position limits, settlement |
| `include/tp/agent.hpp` | `Observation`/`Action`/`Agent` (plain serializable data) |
| `include/tp/bots.hpp` | house bots: market maker, noise traders, informed traders (L0, L1) |
| `include/tp/l2_house.hpp` · `apps/l2_market.cpp` | the same house bots as L2 programs, and a demo that runs a whole L2 market |
| `include/tp/id_mask.hpp` | order ids as players are shown them: scrambled for each match, so they count nothing ([design](../docs/order-numbers-design.md)) |
| `include/tp/log.hpp` · `src/log.cpp` | canonical log + replay hash |
| `apps/run_match.cpp` | CLI |
| `include/tp/l2a_sdk.hpp` | the L2 bot SDK: the bot loop, and `L2Book`, which rebuilds the book from the feed |
| `tests/` | rng, book, market, engine (matching + invariants), determinism/golden, L1, L2a, L2b, house bots, data levels, order numbers; `pace.hpp` for real-time tests on a slow machine |

## Determinism notes (why replays are bit-exact)

- Integers / fixed-point only on the replay path — no floating point feeds an outcome.
- One specified PRNG with our own distribution sampling (`std::*_distribution` is not
  portable); randomness comes from named independent sub-streams off the master seed.
- Ordered containers only; single-threaded matching.
- The golden test pins a known-good hash. CI checks it on both chips on every pull request (ARM Linux and
  x86 Linux). The Mac and the Jetson check it too when the tests are run there.
