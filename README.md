# Trading Playground

[![CI](https://github.com/EricZhang12138/real_trade/actions/workflows/ci.yml/badge.svg)](https://github.com/EricZhang12138/real_trade/actions/workflows/ci.yml)

Write trading strategies in code and compete on a simulated limit-order-book
exchange with play money. Deterministic C++ core, Python strategies, a hosted
arena. No real money, no real market data — it's a game.

## Layout

- **`engine/`** — C++20 core simulator: matching engine, market sim, house bots. Deterministic, seeded. *(M1)*
- **`kit/`** — Python strategy kit: `Strategy` API + `tp-run` to backtest locally. *(M2)*
- **`arena/`** — hosted web arena (FastAPI): upload, sandbox, scheduler, Elo + market-making boards, dataset downloads. *(M3–M4)*
- **`docs/`** — specs + architecture diagram (`docs/Diagram/index.html`); **`PRDs/`** — product requirements.

## Setups at a glance

The setups split into two groups:

- **Local — develop & play** (setups **1–3**): everything runs on your own machine (macOS or Linux). Build the engine, write and backtest strategies, and run the arena web app on `localhost` with dev defaults (SQLite, non-isolating sandbox).
- **Production — deploy the arena** (setup **4**): the *same* arena code on a real **Linux** server, with Postgres and the hardened `gvisor` sandbox.

Do only the setups you need. **Each block starts from the repo root** — `cd` back to
the root between blocks (setup 1 leaves you inside `engine/`). Engine stands alone;
the kit and arena share one venv.

> Comments below are on their own lines. Don't paste a trailing `# ...` onto a
> command line — interactive zsh passes it as an argument and the command fails.

**Prereqs:** C++20 compiler (clang/gcc) · CMake ≥ 3.18 · Python ≥ 3.9 (first native build fetches nanobind over the network).

---

# Local — develop & play

Runs on your own machine (macOS or Linux). Setups 1–3.

## 1 · Engine — C++ core

```sh
cd engine
# configure (out-of-source) + compile all targets
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
# test, then run one match
./build/tp_tests
./build/run_match --seed 42 --steps 2000 --out match.jsonl
cd ..                 # back to repo root for the next setup
```

## 2 · Kit — write & backtest a strategy

```sh
# from the repo root. shared venv for kit + arena
python3 -m venv .venv && .venv/bin/pip install -U pip
# installs the kit and builds its native extension (C++ engine via nanobind)
.venv/bin/pip install ./kit
# backtest the bundled example vs the house bots, then run the tests
.venv/bin/tp-run kit/examples/example_strategy.py --matches 20
.venv/bin/python kit/tests/test_kit.py
```

- Subclass `Strategy`, implement `on_step(obs)` — see **`kit/GUIDE.md`**.
- `--matches K` reports mean profit + win rate; `--out` writes the full log.

## 3 · Arena — run the web app locally

Serves on `localhost` with dev defaults: SQLite, and the `subprocess` sandbox
(**not** a security boundary). For a real server, see setup 4.

```sh
# from the repo root. the arena imports the kit (its C++ engine binding), so install it here too.
# the venv + kit lines are harmless to repeat if you already did setup 2.
python3 -m venv .venv && .venv/bin/pip install -U pip
.venv/bin/pip install ./kit
.venv/bin/pip install fastapi "uvicorn[standard]" sqlalchemy jinja2 python-multipart itsdangerous httpx
# optional: seed a demo leaderboard
PYTHONPATH=arena/src .venv/bin/python -m arena.seed_demo
# serve http://127.0.0.1:8001  (change --port to use a different one)
PYTHONPATH=arena/src .venv/bin/uvicorn arena.web.app:app --reload --port 8001
```

Browser flow: **Login** (email) → **Studio** (backtest vs the house bots inline, then
Validate & upload — sandboxed, not competing yet) → **My strategies → Compete** (promote
one; one active per player) → **Matches → Run a round** → watch the **Leaderboard** (Elo)
and the **MM board** (spread earned / volume quoted), open a match for P&L + log, or grab
past-match logs from **Datasets** (per-match or a `.tar.gz` bundle).

**Config** (env vars): `TP_DB` · `TP_DATA` · `TP_SANDBOX` (`subprocess` dev / `gvisor` deploy) ·
`TP_STEPS` · `TP_RECENT_TRADES_K` · `TP_DATA_LEVEL` (1, 2 or 3; `TP_DATA_LEVEL_L1M` for one league).
Data lands in `arena/arena_data/`.

**The L2a league** (real-time matches between C++ bots) exists only where the arena is told how to reach the
machine that plays them. Build the engine there, then give the arena the command that runs
`engine/tools/l2a_host.py` on it ([design and settings](docs/l2a-league-design.md)):

```sh
# the L2a machine is another one (the Jetson): copy engine/ there, build it, and point the arena at it
ssh user@jetson 'cd tp/engine && cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j6'
export TP_L2A_CMD="ssh user@jetson python3 tp/engine/tools/l2a_host.py"
export TP_L2A_BOT_CORES=1,2,3 TP_L2A_WATCH_CORE=0 TP_L2A_MATCH_CORE=4
# or this machine, for our own bots only where it has no fence (a Mac):
export TP_L2A_CMD="python3 $PWD/engine/tools/l2a_host.py" TP_L2A_FENCE=off
```

**Tests:**
```sh
PYTHONPATH=arena/src .venv/bin/python arena/tests/test_parity.py   # in-process == sandboxed (bit-for-bit)
PYTHONPATH=arena/src .venv/bin/python arena/tests/test_arena.py    # validation + scheduler + scoring
PYTHONPATH=arena/src .venv/bin/python arena/tests/test_web.py      # web flow
PYTHONPATH=arena/src .venv/bin/python arena/tests/test_data_levels.py   # what players see of the book, at each level
```

---

# Production — deploy to a Linux server

Setup 4. The same arena code as setup 3, with dev defaults swapped for prod.

## 4 · Deploy — real server (Linux)

**Linux only** — the `gvisor` sandbox needs the `runsc` Docker runtime, which
can't run on macOS.

```sh
# on the Linux box: C++20 compiler · CMake ≥ 3.18 · Python ≥ 3.9 · Docker + gVisor (runsc)
# 1. same install as setup 3, plus the Postgres driver
python3 -m venv .venv && .venv/bin/pip install -U pip
.venv/bin/pip install ./kit                     # compiles the native engine on Linux
.venv/bin/pip install fastapi "uvicorn[standard]" sqlalchemy jinja2 python-multipart itsdangerous httpx "psycopg[binary]"
# 2. prod config (env vars)
export TP_DB="postgresql+psycopg://user:pass@db-host:5432/arena"   # Postgres, not dev SQLite
export TP_SANDBOX=gvisor                                           # hardened sandbox (fails closed if runsc absent)
export TP_DATA=/var/lib/arena                                      # persistent volume for logs + strategies
# 3. serve: bind all interfaces, no --reload, add workers (do NOT run seed_demo in prod)
PYTHONPATH=arena/src .venv/bin/uvicorn arena.web.app:app --host 0.0.0.0 --port 8001 --workers 4
```

- Put a **reverse proxy + TLS** (nginx/Caddy) in front — don't expose uvicorn directly.
- Run it under **systemd** (or a container) so it restarts on crash/reboot.
- **Security review required** before public use (see Notes) — gvisor hardening must be audited first.

**Postgres** — a managed database, or bring one up locally for testing:
```sh
docker compose -f arena/docker-compose.yml up -d --wait
export TP_DB="postgresql+psycopg://tp:tp@localhost:5432/arena"    # then run uvicorn
docker compose -f arena/docker-compose.yml down -v                # stop + wipe
```

---

## Notes

- **Determinism** is the core guarantee: a match replays identically from its seed; a sandboxed strategy reproduces an in-process one bit-for-bit.
- **Nobody is told the price.** The asset's fair price is hidden from every player in every tier. House bots that know it (informed traders) trade it into the order book, and players read it from there ([design](docs/hidden-price-design.md)). The match seed gives the price away, so it stays secret until a match is over. The numbers on orders and trades say nothing about it either: order ids are scrambled for each match ([design](docs/order-numbers-design.md)).
- **How much of the book players see is a match setting**, the same in every tier: the best bid and ask (1), every price (2, the default) or every order (3). Try `tp-run my_strategy.py --data-level 3` or `engine/build/l2_market --data-level 3` ([design](docs/data-levels-design.md)).
- **Sandbox:** `subprocess` (dev) is **not** a security boundary; `gvisor` (Linux, deploy) is the hardened one — needs a security review before public use.
- **Database:** SQLite in dev, Postgres in prod; dev auth is email-only (prod adds a magic-link).
