# Open Beta — Design Spec (M4, buildable slices)

Dec 17, 2026 · Draft for sign-off

Milestone 4 of the [PRD](../PRDs/Trading%20playground%20PRD.md) is **open beta**. Most of it is ops /
product / legal (below). This spec covers the two slices that are **code, and buildable + testable
locally**: the **market-making board** and **dataset downloads**. Chosen: spread earned = **maker edge
vs. fair price**. **[D#]** = decisions in §8.

## 1. Scope
- **In (built here):** per-agent market-making metrics in the engine, surfaced through the binding and
  stored per match; a **market-making leaderboard** in the arena; **public dataset downloads** (catalog
  + per-match log + a bundle).
- **Out — the open-beta checklist (not code / not local):** public hosting on a Linux host running the
  gVisor sandbox; the **sandbox security review** (PRD's gate); an email provider + magic-link sign-up;
  **setting the target numbers** for the four success measures; legal sign-off. Tracked in §6.

## 2. Engine — market-making metrics
Two per-agent accumulators, computed on the deterministic replay path:
- **`maker_volume`** — qty filled where the agent was the **maker** (its resting order was hit). This is
  "volume quoted" as *liquidity actually provided* (resting-but-never-filled quotes don't count — they'd
  be free to inflate). **[D2]**
- **`spread_earned`** — per maker fill, the favorable distance of the fill price from **that step's
  hidden fair** `f`, × qty: maker sell → `(px − f)`, maker buy → `(f − px)`. Positive = captured spread;
  negative = adversely selected. **[D1]**

Computed in `Engine::submit` when a resting order fills (we already know the maker, its side, and the
fill price; `cur_fair_` is the step's fair). Added to `AgentState` → surfaced on `AgentOutcome`.

**Not added to the hashed canonical log** — they're a deterministic *function* of events already in the
log, so keeping them out preserves the replay fingerprint (and the M1 golden hash) and the M3 parity
check. They ride on `MatchResult.outcomes` only. **[D3]**

## 3. Market-making board (arena)
- **`Participant`** gains `maker_volume` + `spread_earned` (per match), populated by the scheduler from
  the outcome.
- **`/leaderboard/mm`** — aggregate per active strategy: Σ`spread_earned`, Σ`maker_volume`, matches;
  ranked by **total spread earned**, with volume shown alongside. Nav link next to the main board.
- The main (Elo) board is unchanged; this is the second board the PRD asks for.

## 4. Dataset downloads
- **`/datasets`** — a public catalog (no login) of recent finished matches: seed, steps, size, a per-match
  **log download** (reusing `/match/{id}/log`), and the canonical JSONL format (same as `kit`'s
  `data.load`).
- **`/datasets/bundle`** — streams a `tar.gz` of the N most recent logs + an `index.json` (match id,
  seed, steps, log_hash). N capped (default 50) so the bundle is bounded; the cap is logged in the index.
  **[D4]**

## 5. Determinism
Metrics are integer and derived; excluded from the hash (§2), so same seed ⇒ same log_hash as before,
the golden test is unchanged, and in-process == sandboxed parity still holds. Datasets are the existing
logs — unchanged format.

## 6. Open-beta checklist (beyond this code)
- [ ] Linux deployment running the **gVisor** sandbox (`TP_SANDBOX=gvisor`); the guard now fails closed if runsc is absent.
- [ ] **Security review** of the isolation (PRD: required before open beta).
- [ ] Email provider + **magic-link** sign-up (replace dev email-only auth); Postgres as the prod DB.
- [ ] **Targets** set for activation / retention / ranking quality / reliability, and instrumented.
- [ ] Legal sign-off on the "game, not gambling / adults-only / minimal data" positioning.

## 7. Tests / done-when
- **Engine:** a maker filled above fair shows positive `spread_earned` and correct `maker_volume`; below
  fair → negative. `tp_tests` golden hash **unchanged** (metrics excluded from the hash).
- **Parity unchanged:** M3 in-process == sandboxed still holds.
- **Arena:** the MM board aggregates and ranks; `/datasets` lists logs and the bundle downloads.
- **Product done-when (not here):** the four success measures have targets and are being tracked.

## 8. Decisions
| id | decision | choice | note |
|---|---|---|---|
| D1 | spread earned | **maker edge vs. fair price** | `(px−f)` sell / `(f−px)` buy, × qty |
| D2 | volume quoted | **maker fill volume** | provided liquidity; unfilled quotes don't count |
| D3 | metrics in the hash? | **excluded** | derived; keeps replay/golden/parity stable |
| D4 | dataset bundle | tar.gz of N most recent + index.json | N capped (50), logged |
| — | hosting / email / security review / targets / legal | **deferred** | §6 checklist |
