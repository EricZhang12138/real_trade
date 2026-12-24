# Hosted Arena — Design Spec (M3)

Dec 15, 2026 · Draft for sign-off

Milestone 3 of the [PRD](../PRDs/Trading%20playground%20PRD.md): upload + validation, **isolated**
execution, a scheduler, scoring + leaderboard, and match pages. **Done when:** a closed test group's
strategies run daily for a week without incident. Isolating untrusted code is the main engineering risk
and needs a **security review before open beta**.

Decided: **gVisor-hardened containers** (deploy), **full slice built runnable locally** (dev), stack
**FastAPI + SQLAlchemy (SQLite dev → Postgres prod) + Jinja**, reusing the M1 engine + M2 binding.
**[D#]** = decisions in §12.

## 1. Scope
- **In:** accounts (minimal/invite), one active strategy per player, upload + sandboxed validation,
  **out-of-process sandboxed execution**, a scheduler (many seeded matches/day, random seating), a
  rating + leaderboard, match pages (pnl-over-time, trades, downloadable log), reproducible matches.
- **Out (M4+):** the market-making board, public sign-up, hosted dataset downloads, real email
  delivery, and production hardening — the security review and the Linux kernel-sandbox validation
  happen on a Linux host, not here.

## 2. Architecture — reuse M1/M2, add a process boundary
```
 Scheduler ──forms──► Match worker (trusted, Python)
                         │ run_match_players()  ── house bots run in-process (C++)
                         │ each player = RemoteStrategy proxy (a kit Strategy)
                         ▼
                      tp_core engine (deterministic)  ──Observation──►  ┌───────────── sandbox ─────────────┐
                         ▲                              ◄──Action────    │ strategy host (untrusted Python)  │
                         └── writes canonical log + MatchResult          │  user Strategy + ported rng       │
                                                                         └───────────────────────────────────┘
```
- The engine and both runtimes still attach at the **same `Agent` contract**. In the arena each player
  is a `RemoteStrategy` (a kit `Strategy`) whose `on_step` ships the integer Observation to a sandboxed
  process and reads back the Action. House bots stay in-process. **The engine never runs untrusted
  code in its own process.** **[D1]**
- Determinism is preserved: same seed ⇒ same observations ⇒ same actions (strategies are deterministic;
  their `self.rng` is a Python port of the engine's sub-stream, seeded from the match). Matches replay
  from `(seed, config, pinned strategy versions)`. **[D2]**

## 3. Isolation  (the main risk)
- **Deploy (Linux): gVisor (runsc) container per strategy process** — no network (`--network none`),
  read-only rootfs + tmpfs scratch, all caps dropped, non-root, `--no-new-privileges`, cgroup v2 caps
  (CPU, memory, pids), and a wall-clock deadline. gVisor's user-space kernel contains syscalls so
  CPython "just works" without hand-tuned seccomp. **[D3]**
- **Dev (here): `SubprocessSandbox`** — a plain subprocess with `resource` rlimits (CPU, address space,
  file size) + a timeout + a scratch cwd. Enough to develop against; **not** a security boundary.
- One `Sandbox` interface, backend chosen by config. Validation runs uploaded code **in the sandbox**,
  never bare. A step that times out or the process dying ⇒ that player forfeits the step (no action),
  logged; repeated/validation failure ⇒ strategy deactivated.

## 4. Strategy protocol  (newline-delimited JSON, integers only)
- `start`  → `{rng_seed, agent_id, config}`; harness seeds its ported rng = `Rng(rng_seed)`. `rng_seed` is
  the engine's one-way `agent_seed(match seed, id)`. The match seed itself never enters the sandbox: it would
  give away the hidden fair price ([hidden-price-design.md](hidden-price-design.md)).
- `step`   → `{obs}`  ⇒  reply `{orders:[[side,type,px,qty]], cancels:[id]}`.
- `end`    → `{result}`.
- Chosen for debuggability and to match the integer-only log ethos; latency is a non-goal. **[D4]**

## 5. Scheduler & matchmaking
- A round pulls the pool of **active** strategies, forms matches of K players + house bots with
  **seeded random seating**, assigns each a fresh match seed, runs them via the worker, stores results,
  updates ratings. Runs many matches per strategy per round. **[D5]**
- Collusion mitigations from the PRD: **one active strategy per player**, random seating. A dev
  `schedule_round()` is callable on demand (a cron/queue drives it in prod).

## 6. Scoring
- **Rating:** multiplayer Elo from finishing position — each ordered pair in a match contributes an
  Elo update, scaled by field size. New strategies start at 1000. **[D6]**
- **Leaderboard:** rating, matches played, average profit (per the PRD). The market-making board
  (volume quoted, spread earned) is **M4** — we already record volume, so it's cheap to add later.

## 7. Data model (SQLAlchemy)
`User`(email) · `Strategy`(owner, code, version, active, created) · `Match`(seed, config_json, status,
created) · `Participant`(match, strategy|bot_name, seat, position, cash, pnl, rank) ·
`Rating`(strategy, rating, matches_played, avg_profit) · logs stored as files, path on `Match`.

## 8. Web / API (FastAPI + Jinja, server-rendered)
- **Accounts:** dev auth is **email-only** — find-or-create a user by the submitted email plus an
  adults-only checkbox (no password, no link). Magic-link delivery + a verified identity is a deploy
  item (TODO item 3); it is **not** built yet, so dev auth is spoofable by design and dev-only.
- **Pages:** upload (replaces your one active strategy) · leaderboard · your matches · match detail
  (pnl-over-time from the log, trades, **download log**).
- **API:** `POST /upload`, `GET /leaderboard`, `GET /matches`, `GET /match/{id}`, `GET /match/{id}/log`.

## 9. Dev vs. deploy
| concern | dev (here) | deploy (Linux) |
|---|---|---|
| sandbox | `SubprocessSandbox` (rlimits+timeout) | gVisor container |
| database | SQLite | Postgres (same SQLAlchemy models) |
| auth | **email-only** (find-or-create by email + adult checkbox; no link yet) | magic-link delivery (TODO item 3) |
| scheduler | `schedule_round()` on demand | cron / queue worker |

## 10. Tests / done-when
- **Parity (the key check):** a strategy run **out-of-process through the sandbox** yields the **identical
  `log_hash`** as the same strategy run in-process (M2). Proves the bridge is faithful.
- **rng port parity:** the Python rng matches the C++ `Rng` draw-for-draw.
- **Sandbox:** dev sandbox enforces timeout + rejects obviously bad uploads (best-effort on macOS).
- **Scheduler/scoring:** a round runs N matches, persists results, updates ratings & leaderboard.
- **Human gate:** a closed group runs daily for a week without incident (needs Linux + security review).

## 11. Build order (full slice)
1. Extend the kit binding with `run_match_players` (N players + house bots).
2. rng port + protocol + `SubprocessSandbox` + strategy host harness.
3. Match worker (`RemoteStrategy` proxy) → **parity test** vs in-process.
4. DB models + scheduler + scoring → a `schedule_round` that persists + rates.
5. Upload + sandboxed validation.
6. FastAPI app + templates (leaderboard, upload, matches, match detail + log download).
7. `seed_demo` end-to-end: create users, upload strategies, run rounds, serve the leaderboard.

## 12. Decisions & open questions
| id | decision | choice | note |
|---|---|---|---|
| D1 | execution model | out-of-process, engine never runs untrusted code | reuses the Agent contract |
| D2 | determinism | ported rng + pinned versions ⇒ replayable | parity with in-process |
| D3 | isolation (deploy) | gVisor container, no net / RO fs / cgroup caps | security review before beta |
| D4 | protocol | NDJSON, integers only | debuggable; latency a non-goal |
| D5 | matchmaking | seeded random seating, 1 active strategy/player | collusion mitigations |
| D6 | rating | multiplayer Elo from finishing position | start 1000; Glicko2 later if needed |
| ✓ | MM board / public signup / datasets | **shipped in M4** (open-beta-design.md) | live to-dos: [/TODO.md](../TODO.md) |
