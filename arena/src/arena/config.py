"""Arena settings (env-overridable). Dev defaults run entirely on this box."""
import os
import pathlib

_ARENA = pathlib.Path(__file__).resolve().parents[2]          # the arena/ dir
DATA_DIR = pathlib.Path(os.environ.get("TP_DATA", _ARENA / "arena_data"))
LOGS_DIR = DATA_DIR / "logs"
STRATEGIES_DIR = DATA_DIR / "strategies"

# SQLite by default (dev); set TP_DB to a Postgres DSN for prod, e.g.
#   TP_DB=postgresql+psycopg://user:pass@host:5432/arena
DB_URL = os.environ.get("TP_DB", f"sqlite:///{(DATA_DIR / 'arena.db').as_posix()}")
SANDBOX_BACKEND = os.environ.get("TP_SANDBOX", "subprocess")   # "subprocess" (dev) | "gvisor" (deploy)

PLAYERS_PER_MATCH = int(os.environ.get("TP_PLAYERS_PER_MATCH", "3"))
STEP_BUDGET_MS = float(os.environ.get("TP_STEP_BUDGET_MS", "50"))   # soft per-step budget
STEP_TIMEOUT_S = float(os.environ.get("TP_STEP_TIMEOUT_S", "5"))    # hard per-step wall-clock

# Season market rules — arena-level overrides applied to every match (the PRD
# notes market rules may change by season). Each defaults to the engine's own
# default; retune per season via env or here, and apply them in one place
# (scheduler.build_match_config). Add new knobs alongside these.
MATCH_STEPS = int(os.environ.get("TP_STEPS", "2000"))              # match length
RECENT_TRADES_K = int(os.environ.get("TP_RECENT_TRADES_K", "10"))  # steps of trade history agents see

# Leagues = execution tiers (docs/arena-leagues-design.md). Separate boards,
# separate ratings — P&L is not comparable across different physics.
#   l0  — lock-step round (speed-neutral)
#   l1m — L1 virtual-time, METERED compute: the work on_md does is the latency
LEAGUES = ("l0", "l1m")
DEFAULT_LEAGUE = "l0"

# l1m season knobs. Metering slows real time 10-50x, so the sandbox step
# timeout must stay generous relative to strategy work per tick.
L1_TICK_NS = int(os.environ.get("TP_L1_TICK_NS", "1000000"))        # 1 ms virtual tick
L1_FEED_NS = int(os.environ.get("TP_L1_FEED_NS", "0"))              # MD latency (equal for all)
L1_HOUSE_COST_NS = int(os.environ.get("TP_L1_HOUSE_COST_NS", "1000"))  # house bots' declared cost
NS_PER_OPCODE = int(os.environ.get("TP_NS_PER_OPCODE", "10"))
NS_PER_C_CALL = int(os.environ.get("TP_NS_PER_C_CALL", "50"))


def ensure_dirs():
    LOGS_DIR.mkdir(parents=True, exist_ok=True)
    STRATEGIES_DIR.mkdir(parents=True, exist_ok=True)
