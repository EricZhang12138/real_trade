# L2a (Phase D) — Engineering Handoff

> **HISTORICAL (superseded Dec 22, 2026).** Phase D shipped the next day — and E, the bug-review pass and
> the arena leagues after it. Everything this document lists as "open", "deferred", a "watch-out" or a
> "first task" is either done or tracked in [/TODO.md](../TODO.md), the single live list. Kept as a record
> of the plan and the capability sweep (note: §4's "2 clusters × 3 cores" was corrected in D1 — the real
> topology is 4+2).

**Date:** 2026-12-21 · **Repo:** `/Users/ericzhang/Documents/ideas/trading_games` · **Current branch:** `phase-b-l1`

This document hands off the "Tier L2a — real, you-host" work to the next agent. It is self-contained:
read it top to bottom and you have everything needed to start building without re-discovering the codebase.

---

## 0. TL;DR — what to do next

1. **Target is chosen:** build L2a on a **Jetson Orin Nano** (real Linux, aarch64) reachable over SSH. The
   developer's Mac (macOS/Apple Silicon) can't provide the Linux isolation primitives L2a needs; the nano can.
2. **Ordering is decided:** go **straight to L2a (Phase D)**. Phase C (metered L1) is deferred — it's
   independent of L2a (L2a uses real wall-clock, so bytecode metering is irrelevant to it).
3. **First task is D0:** clone/sync the repo onto the nano, `pip install nanobind`, build, and run the test
   suite — specifically to confirm the **golden determinism hashes match bit-for-bit on aarch64**. That proves
   the fixed-point + RNG determinism is portable (Mac ↔ ARM) before anything else is built on top.
4. Create a branch for the work, e.g. `git checkout -b phase-d-l2a` off `phase-b-l1`.

---

## 1. Project context

**Trading Playground** — a deterministic, seed-reproducible market-simulation "game": a C++ matching engine
(`engine/`), a Python strategy SDK + nanobind bindings (`kit/`), and a FastAPI "arena" web/scheduler
(`arena/`). Players write strategies; matches are bit-reproducible from a seed.

**The four-tier execution model** (`docs/execution-tiers-design.md`) — one shared match core, four tiers that
differ only in **what assigns timestamps (the clock)** and **how messages travel (the transport)**:

| Tier | Clock | Transport | "Fast" means | Reproduce by | Status |
|---|---|---|---|---|---|
| **L0 Round** | virtual, lock-step | in-proc / pipe | — (shuffle neutralizes speed) | **seed** | ✅ done (Phase A) |
| **L1 Modeled** | virtual, event-driven | in-proc, metered | less compute (deterministic cost) | **seed** | ✅ declared-latency (Phase B); metering (Phase C) **open** |
| **L2a Real / you host** | **real wall-clock** | **shm SPSC rings** | real tick-to-trade, equal HW | **recorded tape** | ⬅ **this handoff (Phase D)** |
| **L2b Real / they host** | real wall-clock | network gateway | real tick-to-trade, their HW | recorded tape | ⬜ future (Phase E) |

Tiers are **separate leagues** — P&L isn't comparable across different physics; rating/Elo math is shared.

**An interactive diagram of this model** was recovered to `docs/Diagram/trading-tiers-map.html` (title:
"Execution tiers — what actually differs"). It is **untracked / not committed** — recovered from a session
transcript after the `/tmp` original was cleared. Consider `git add`-ing it.

---

## 2. What L2a is (the spec)

Source of truth: `docs/execution-tiers-design.md` §5 (L2a), §8 (determinism), §10 (phased plan, Phase D row),
§11–12 (hard problems, decisions). Key points:

- **Real-time core** pinned to an isolated core, **busy-polling SPSC ring buffers** from each participant;
  receipt `ts` taken from a hardware counter at pull time; ties broken by arrival seq.
- **Participants** are processes, each pinned to its **own dedicated isolated core**; CPU frequency locked
  (no turbo/scaling) so timing is stable. Identical cores ⇒ hardware-equalized ⇒ the race measures **code,
  not silicon**.
- **Feed fairness [D-L2a]:** market data broadcast to all participants at **equal latency** (shm broadcast,
  equal read offset). The feed edge is as decisive as the order-path edge — equalize both.
- **Isolation vs latency:** gVisor's syscall jitter is unacceptable on the hot path. Isolate with
  seccomp-bpf + namespaces + cgroups + no-net on isolated cores (not gVisor).
- **Determinism → tape-replay:** record every inbound msg with authoritative `(ts, seq)` + every MD event;
  replay re-feeds the core bit-identically. **Golden-hash the tape, not the seed** (L2a can't regenerate from
  a seed — real timing is non-deterministic input).
- **Language:** L2 ships **C++/Rust** client SDKs (Python allowed but uncompetitive).

**Acceptance (Phase D done-when):** two C++ bots race; faster tick-to-trade wins the pick-offs; the recorded
tape replays bit-identical.

---

## 3. Current codebase architecture (where L2a plugs in)

The architecture is **Match core → Sequencer → Driver (per-tier) → Participant**. Phase A extracted the
`MatchCore` seam; L0 and L1 are **sibling drivers** on it. **L2a is a third sibling driver** — it reuses
`MatchCore`, `book`, `market`, `log` (tape), `rng`, and the fixed-point types **unchanged**.

### 3.1 The MatchCore seam (THE keystone — reuse as-is)
- `engine/include/tp/match_core.hpp` — `class MatchCore` (lines ~41–74) and the wire format `struct SeqMsg`
  (lines ~28–35). Pure function of an ordered `(ts, seq, msg)` stream + fair price. No RNG, no polling, no
  driver knowledge.
- `engine/src/match_core.cpp` — `apply()` dispatch (lines ~96–100) → `submit()` / `do_cancel()`; price-time
  matching, self-trade prevention, maker/taker fees, position limits, maker metrics (`spread_earned`).

```cpp
struct SeqMsg {                 // the wire format ALL tiers share
  int64_t ts = 0;              // authoritative wall-clock (L2a) or virtual time (L0/L1)
  Seq     seq = 0;            // intra-ts tiebreak, assigned at apply/enqueue
  AgentId agent = 0;
  bool    is_cancel = false;
  NewOrder order{};           // when !is_cancel
  OrderId  cancel_id = 0;     // when is_cancel
};

class MatchCore {
  void init_agents(int n);
  void set_fair(Price f);
  void apply(const SeqMsg& m, std::vector<Trade>& trades, std::vector<RejectRecord>& rejects); // atomic op
  const AgentState& state(AgentId a) const;
  const OrderBook&  book() const;
  int64_t total_volume() const;
};
```

### 3.2 The drivers (L2a will be a third one)
- **L0** `engine/src/engine.cpp` (`step_once`, lines ~56–76): advance fair → poll all agents in fixed order →
  **Fisher-Yates shuffle** (`match:shuffle` RNG) → flatten to `SeqMsg{ts=step, seq++}` → `core_.apply()`.
  Speed is neutralized by design.
- **L1** `engine/src/l1_engine.cpp` + `engine/include/tp/{l1_engine,events}.hpp`: a **discrete-event sim**.
  `EventQueue` is a min-priority queue keyed `(ts, seq)` (`events.hpp` `Cmp`, lines ~46–51). `on_tick` (lines
  ~31–79) advances the continuous fair, wakes participants with signal MD, runs their callbacks, and
  **schedules arrivals** at `ts_arr = now_ + feed_latency_ns + latency_[agent]` (lines ~67–68 — this is the
  declared-latency knob). `run` (lines ~81–109) dispatches events in `(ts, seq)` order, calling
  `core_.apply()` on `Apply` events. **Arrival time replaces the shuffle** — reacting earlier wins.

### 3.3 The tape / canonical log (extend for L2a)
- `engine/include/tp/log.hpp`, `engine/src/log.cpp`. Deterministic JSONL, integers only. FNV-1a running hash
  (`mix`, lines ~8–10). L0 schema: `{"t",...}`. L1 schema already keyed `(ts,seq)`: tick records
  `{"k":"tk","ts",...}` (`record_l1_tick`) and apply records `{"k":"ap","ts","sq","ag",...}`
  (`record_l1_apply`), lines ~49–99.
- **Golden hash test:** `engine/tests/test_l1.cpp:96–102` — `default_config(42)` × 1000 ticks must hash to
  `GOLDEN = 6125148274394895430ULL`. L0 has its own golden in `test_engine.cpp`.
- For L2a: record every inbound `SeqMsg` with its real `(ts,seq)` + MD events (reuse/extend the `"ap"`/`"tk"`
  schema, or add `"k":"l2"`). Replay = feed recorded `SeqMsg`s back through `MatchCore` in order → identical
  hash.

### 3.4 Determinism primitives (reuse unchanged — and the reason D0 matters)
- `engine/include/tp/types.hpp` — `Price/Qty/Cash = int64_t`; `round_div` round-half-to-even (lines ~48–56).
  **No floating point on the replay path.**
- `engine/include/tp/rng.hpp` — portable **xoshiro256\*\*** + SplitMix64 seed expansion; independent named
  sub-streams via `make_stream(seed, name, id)` (lines ~70–74): `market`, `agent:<id>`, `signal:<id>`,
  `match:shuffle`.
- `engine/include/tp/market.hpp` — mean-reverting fixed-point fair price, integer-only (`advance`, ~17–21).
- Because all of this is integer-only and endianness-stable, the **golden hashes should match on aarch64**.
  Confirming that in D0 is the portability proof.

### 3.5 Python SDK + bindings (not needed for L2a's C++ clients, but context)
- `kit/src/tradingplayground/strategy.py` — `Strategy` base: `on_start/on_step/on_md/on_end`, `limit/market/
  cancel` helpers, `_act()` adapter. `on_md` defaults to `on_step` (L0 shim).
- `kit/src/bindings.cpp` — `PyStrategyAgent` (nanobind) forwards `act()` to Python; `run_match` / `run_l1_match`.
- L2a participants are **C++/Rust processes over shm**, so they do **not** go through nanobind. The Python SDK
  is unaffected by L2a.

### 3.6 Build system
- `engine/CMakeLists.txt` — `tp_core` static lib (`book, log, match_core, engine, l1_engine, config`), plus
  `run_match` CLI and `tp_tests` (zero-dependency harness, run via `ctest`). Needs CMake ≥ 3.16, C++20.
- `kit/CMakeLists.txt` — `add_subdirectory(../engine)`, then `nanobind_add_module(_core src/bindings.cpp)`.
  Needs CMake ≥ 3.18 and `pip install nanobind`.

### 3.7 What does NOT exist yet (all Phase D new work)
SPSC ring buffer, shared-memory transport, ARM hardware-timestamp reader, CPU pinning/affinity, cgroup/
seccomp isolation, the C++ participant client SDK, real-time jitter measurement. The seam is clean and the
tape format is ready — none of the existing files need to change.

### 3.8 Git state
```
f710de3 feat(l1): Python event SDK + sandbox parity (Phase B3)
9d239ba test(l1): prove the declared-latency knob changes P&L (Phase B4)
20cd36b feat(l1): event-driven match + latency-ordered fills (Phase B2)
798c15f feat(l1): discrete-event core for Tier L1 (Phase B1)
a47c5f8 refactor(engine): extract MatchCore seam under the matcher (Phase A)
6948d23 docs: add four-tier execution model design (L0/L1/L2a/L2b)
c7f050c Initial import
```
Branches: `main`, `phase-a-sequencer`, `phase-b-l1` (current), `origin/main`. Design each phase on its own
branch — make `phase-d-l2a` off `phase-b-l1`.

---

## 4. The build target — Jetson Orin Nano

### 4.1 Access (already set up)
- **SSH:** `ssh ericzhang@192.168.55.1` — **passwordless key auth works** (Mac's `~/.ssh/id_ed25519`, public
  key already installed in the nano's `authorized_keys`). No password needed for automation.
- Link is **USB-C device mode** (nano is `192.168.55.1`, ~0.9 ms RTT). Hostname: `Eric12138`.
- `sudo` on the nano will prompt for a password (the developer has it) — flag when a step needs root
  (`nvpmodel`, `jetson_clocks`, cgroup/cpuset writes, bootloader edits).

### 4.2 Capability sweep (measured 2026-12-21)

| Dimension | Value | Consequence for L2a |
|---|---|---|
| OS / kernel | Ubuntu 22.04.5 LTS, `5.15.148-tegra`, **PREEMPT** (not PREEMPT_RT) | Full Linux isolation toolkit; non-RT ⇒ some scheduler/IRQ jitter (tighten later). |
| JetPack / L4T | R36.4.4 (JetPack 6.x) | Modern userspace. |
| Arch / CPU | **aarch64**, **6× Cortex-A78AE**, 1 thr/core, **2 clusters: cores 0–3 + cores 4–5** (measured in D1; `lscpu`'s "3 cores per cluster" is wrong — sysfs `cluster_id` and the ping-pong latency matrix both show 4+2), 115–1728 MHz | Carve a dedicated RT core + pinned participant cores. **Pin competing participants to the same cluster** (cross-cluster asymmetry would bias the race). Cluster 0's four cores fit sequencer + up to 3 participants; leave 4–5 for the OS. |
| cgroup | **v2** (`cgroup2fs`) | Runtime **isolated cpuset partition** (`cpuset.cpus.partition=isolated`) — soft core isolation **without reboot**. Start here. |
| Boot cmdline | **no** `isolcpus` / `nohz_full` | Hard tickless isolation later = edit `/boot/extlinux/extlinux.conf` `APPEND` + reboot. Deferred. |
| Power / clocks | `nvpmodel` **25W (Super)**; governor **schedutil** | `sudo jetson_clocks` locks max freq = ARM "disable turbo" for stable timing. Consider `performance` governor too. |
| HW timer | ARM generic timer, **~31 MHz (≈32 ns)** (BogoMIPS 62.50) | Timestamp via `cntvct_el0`; read freq from `cntfrq_el0`. 32 ns is fine for tick-to-trade; if finer needed, enable PMU cycle counter (CCNT) — needs a kernel module / `perf`. |
| Toolchain | g++ 11.4 (C++20 ✓), CMake 3.22.1, Python 3.10.12, **nanobind NOT installed** | Engine + kit build as-is; `pip install nanobind` for the Python module (not needed for pure-C++ L2a). |
| Resources | 7.4 GiB RAM, 31 GB free / 57 GB | Ample. |

### 4.3 ARM-specific notes (x86 → aarch64 translations)
- **`rdtsc` → `cntvct_el0`:** `uint64_t t; asm volatile("mrs %0, cntvct_el0" : "=r"(t));` Frequency:
  `asm volatile("mrs %0, cntfrq_el0" : "=r"(f));`. Prefer this over `clock_gettime(CLOCK_MONOTONIC_RAW)` on
  the hot path (no syscall), but validate monotonicity across cores.
- **Pinning:** `sched_setaffinity` / `pthread_setaffinity_np`.
- **Soft isolation (no reboot):** cgroup-v2 cpuset — create a child cgroup, set `cpuset.cpus` to the target
  core(s) and `cpuset.cpus.partition=isolated`, move the process in. Verify the core is drained of other
  tasks. (Needs root.)
- **Hard isolation (reboot):** add `isolcpus=<n>,<m> nohz_full=<n>,<m> rcu_nocbs=<n>,<m>` to the extlinux
  `APPEND`, reboot, confirm via `/proc/cmdline`. Also move IRQ affinity off the isolated cores.
- **Clock lock:** `sudo nvpmodel -m <maxn/super mode>` then `sudo jetson_clocks` (persist with
  `jetson_clocks --store` if you want to restore).
- **seccomp-bpf:** standard on this kernel; use for participant sandboxing on the hot path instead of gVisor.

---

## 5. Decisions locked

| id | decision | rationale |
|---|---|---|
| Platform | **Develop L2a on the Jetson Orin Nano** (aarch64 Linux) | macOS lacks isolcpus/pinning/seccomp; the nano has them all. |
| Ordering | **L2a now; Phase C (metered L1) deferred** | C and D are independent — L2a uses real wall-clock, so metering is orthogonal. |
| Structure | **L2a = a third sibling driver (`L2aCore`)** on the existing `MatchCore` seam | Reuse `MatchCore`/book/market/log/rng/fixed-point unchanged (as L0/L1 do). |
| Determinism | **Tape-replay** (record `(ts,seq)` + MD, replay re-feeds `MatchCore`); golden-hash the tape | Real timing can't be regenerated from a seed (tiers spec §8, [D-L2a]). |
| Isolation | **cgroup-v2 cpuset first (no reboot), isolcpus/nohz_full later**; seccomp over gVisor | Make progress now; tighten jitter when the architecture works. |
| Dev workflow | Write code in the **Mac repo** (version-controlled) → sync to nano → **build/test on nano over SSH** | L2a systems code is Linux/ARM-only; guard it behind platform `#ifdef`s or a **Linux-only CMake target** so the Mac build stays green. |

---

## 6. Phase D plan (each step runnable + tested, mirroring the B1–B4 style)

- **D0 — Bootstrap & ARM parity.** Clone/sync repo onto nano, `pip install nanobind`, build `tp_core` +
  `tp_tests`, run `ctest`. **Gate: the L0 and L1 golden FNV hashes must match bit-for-bit on aarch64**
  (`test_l1.cpp` GOLDEN `6125148274394895430`). This proves the determinism contract is portable before
  building on it. Also build the kit `_core` module to confirm nanobind works on ARM.
- **D1 — Portable `Clock` seam.** `cntvct_el0`/`cntfrq_el0` reader behind a `Clock` interface (virtual clock
  for L0/L1, arch-timer for L2a). Microbench read overhead + resolution; confirm `cntfrq_el0` actual value.
- **D2 — SPSC shm ring.** Lock-free, cache-line-padded (64-byte; check A78AE line size) single-producer/
  single-consumer ring in POSIX shared memory (`shm_open`/`mmap`). Two-process loopback test across two
  pinned cores; measure one-way latency.
- **D3 — `L2aCore` driver.** Real-time busy-poll loop: pull `SeqMsg` from each inbound ring, stamp `ts` from
  the arch timer at pull, `core_.apply()` (unchanged), broadcast MD on **equal-latency** outbound rings.
  Tape-record `(ts,seq)` + MD.
- **D4 — C++ participant client SDK.** Connect to shm, subscribe MD, send orders/cancels, pin to a core.
  Ship a couple of reference bots (a maker/quoter and a signal-taker) to exercise pick-offs.
- **D5 — Fairness harness + acceptance.** cgroup-v2 isolated cpuset + `jetson_clocks`; two bots race →
  **faster tick-to-trade wins the pick-offs**; **tape replays bit-identical**. Pin competitors to the same
  cluster. Measure/report jitter.

D0–D2 are safe, portable foundations; D3–D5 are the real-time core proper.

---

## 7. Open questions / watch-outs

- **L2 submission model (open, tiers §12):** upload source (controlled compile on a trusted toolchain) vs.
  connect a pre-built binary. Affects the SDK + isolation design. Decide before D4 hardens.
- **Timer resolution:** confirm `cntfrq_el0`; ~32 ns may be coarse for very tight races — PMU cycle counter
  (CCNT) is an option but needs enabling (kernel module/`perf`) and is per-core.
- **Non-RT kernel jitter:** PREEMPT (not RT) + no isolcpus yet ⇒ expect jitter until D5 isolation. Don't
  conclude "unfair" before locking clocks + isolating cores + moving IRQs.
- **2-cluster topology:** measured in D1 as **4+2** (cluster 0 = cores 0–3, cluster 1 = cores 4–5), not 2×3.
  Cacheline ping-pong: ~96 ns one-way within a cluster, ~288–352 ns across. Keep competing participants
  (and the sequencer) on cluster 0; reserve cores 4–5 for OS/housekeeping, and measure.
- **Feed fairness [D-L2a]:** the equal-latency MD broadcast is as important as the order path — design the
  outbound rings so every participant reads at an equal offset/time. Easy to get subtly wrong.
- **`sudo` steps need the developer:** `nvpmodel`, `jetson_clocks`, cgroup writes, bootloader edits, reboots.
  Batch and flag them.
- **Phase C (deferred):** metered L1 (`compute_latency_ns` → bytecode-counted via settrace/opcode counting),
  and metering granularity (per-bytecode vs basic-block table) remain open. Not blocking L2a.

---

## 8. First commands for the next agent (D0)

Verify access, then bootstrap on the nano (adjust the sync method to taste — `git` if the repo is reachable
from the nano, else `rsync` from the Mac):

```bash
# from the Mac — confirm passwordless access
ssh ericzhang@192.168.55.1 'echo OK; uname -sm; nproc'

# sync the repo to the nano (rsync excludes build dirs / venvs)
rsync -az --delete \
  --exclude '.git' --exclude 'build' --exclude '.venv' --exclude 'node_modules' \
  /Users/ericzhang/Documents/ideas/trading_games/ ericzhang@192.168.55.1:~/trading_games/

# build + test the existing engine on aarch64 (the parity gate)
ssh ericzhang@192.168.55.1 'bash -lc "
  cd ~/trading_games/engine &&
  cmake -S . -B build -DCMAKE_BUILD_TYPE=Release &&
  cmake --build build -j6 &&
  cd build && ctest --output-on-failure
"'
# PASS criterion: all tests green AND the L0/L1 golden hashes match (same values as on the Mac).
```

If the golden hashes match → determinism is portable; proceed to D1. If they differ → stop and investigate
(likely a non-portable assumption somewhere — endianness, type width, or an accidental float) before building
the real-time core on top.

---

## 9. Key file index

| Thing | Path | Notes |
|---|---|---|
| Tiers design (source of truth) | `docs/execution-tiers-design.md` | §5 L2a, §8 determinism, §10 phases, §12 decisions |
| L1 design | `docs/l1-modeled-latency-design.md` | the sibling-driver pattern L2a follows |
| Recovered tiers diagram | `docs/Diagram/trading-tiers-map.html` | untracked — consider committing |
| MatchCore seam | `engine/include/tp/match_core.hpp` + `src/match_core.cpp` | reuse unchanged; `SeqMsg`, `apply()` |
| L0 driver | `engine/src/engine.cpp` | shuffle + apply (`step_once`) |
| L1 driver | `engine/src/l1_engine.cpp`, `include/tp/{l1_engine,events}.hpp` | DES, `(ts,seq)` queue, latency add ~67–68 |
| Tape / log | `engine/src/log.cpp`, `include/tp/log.hpp` | FNV-1a; L1 `"tk"`/`"ap"` records keyed `(ts,seq)` |
| Golden test | `engine/tests/test_l1.cpp:96–102` | GOLDEN `6125148274394895430` |
| Determinism | `engine/include/tp/{types,rng,market}.hpp` | fixed-point, xoshiro256**, mean-reverting fair |
| Engine build | `engine/CMakeLists.txt` | `tp_core`, `run_match`, `tp_tests` (ctest) |
| Kit build | `kit/CMakeLists.txt`, `kit/src/bindings.cpp` | nanobind `_core` (not needed for C++ L2a) |

---

*End of handoff. The seam is clean, the tape format is ready, the board is provisioned and reachable. Start
with D0 and prove ARM parity before building the real-time core.*
