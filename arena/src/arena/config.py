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


def ensure_dirs():
    LOGS_DIR.mkdir(parents=True, exist_ok=True)
    STRATEGIES_DIR.mkdir(parents=True, exist_ok=True)
