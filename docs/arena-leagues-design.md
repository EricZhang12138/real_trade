# Arena leagues — tiers as separate competitions

Dec 22, 2026 · Draft for sign-off

Wires the v2 execution tiers into the arena as **leagues**, per the tiers spec's rule: *tiers are separate
leagues — P&L is not comparable across different physics; rating math is shared.*

| id | decision | rationale |
|---|---|---|
| **D-LG1** | **League = execution tier.** v1 ships `l0` (lock-step round, today's game) and `l1m` (L1 virtual-time with **metered** compute). One ACTIVE strategy per player competes in *every* league — `on_md` defaults to `on_step`, so an L0 strategy runs on L1 unchanged; zero player migration work. | Separate physics, separate boards; shared Elo math (`scoring.elo_deltas` untouched). Latency-aware players override `on_md` and win the l1m board. |
| **D-LG2** | **Schema:** `Match.league` + `Match.runtime` (the CPython version that metered the match — counts are version-canonical [D-C2], so the board's unit of account is pinned); `Rating` becomes composite-keyed `(strategy_id, league)`. Dev SQLite has no migrations: delete `arena_data/arena.db` and reseed. | Ratings must never mix across physics. Recording the runtime makes an l1m board auditable: a CPython upgrade is a new season, not silent re-pricing. |
| **D-LG3** | **Scheduler:** `schedule_round(..., league)`; the `l1m` path calls `run_one_l1_match(metered=...)` with season knobs from config (`TP_L1_TICK_NS`, `TP_NS_PER_OPCODE`, `TP_NS_PER_C_CALL`, house declared cost). Scoring updates only that league's rating rows. | One scheduler, one branch point (`run_and_store`), same seeding/seating/storage for every league. |
| **D-LG4** | **Web:** `?league=` tabs on the leaderboard and MM board; league chips on matches/match/datasets; admin run-round runs one round per league; the log preview reads both record schemas (`"t"` step rows and `"tk"`/`"t2"` tick rows). | The league is a filter everywhere a number could otherwise be cross-physics nonsense. |

**Since Dec 25, 2026:** each league also has a data level, how much of the book its players are shown
(`TP_DATA_LEVEL`, `TP_DATA_LEVEL_<LEAGUE>`; default 2, which is what both leagues always gave). A match records
it, the leaderboard says it, and an upload has to work at every level a league plays at
([data-levels-design.md](data-levels-design.md)).

**Done-when:** an l1m round schedules, runs sandboxed-metered, stores `league="l1m"` + runtime, and moves only
l1m ratings; l0 ratings are untouched by l1m play (and vice versa); both boards render filtered; all existing
suites stay green. **Deferred:** tracked in [/TODO.md](../TODO.md) — L2a/L2b leagues under item 1; seasons/promotion parked.
