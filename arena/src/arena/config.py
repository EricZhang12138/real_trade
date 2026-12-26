"""Arena settings (env-overridable). Dev defaults run entirely on this box."""
import os
import pathlib
import shlex
import sys

# Deploy mode. Dev defaults are convenient but NOT safe for a public host; set
# TP_ENV=prod to turn on the fail-closed checks in check_prod_config().
ENV = os.environ.get("TP_ENV", "dev").strip().lower()
IS_PROD = ENV in ("prod", "production")

_ARENA = pathlib.Path(__file__).resolve().parents[2]          # the arena/ dir
DATA_DIR = pathlib.Path(os.environ.get("TP_DATA", _ARENA / "arena_data"))
LOGS_DIR = DATA_DIR / "logs"
STRATEGIES_DIR = DATA_DIR / "strategies"

# SQLite by default (dev); set TP_DB to a Postgres DSN for prod, e.g.
#   TP_DB=postgresql+psycopg://user:pass@host:5432/arena
DB_URL = os.environ.get("TP_DB", f"sqlite:///{(DATA_DIR / 'arena.db').as_posix()}")
SANDBOX_BACKEND = os.environ.get("TP_SANDBOX", "subprocess")   # "subprocess" (dev) | "gvisor" (deploy)

# Session cookie signing key. Dev uses a fixed, clearly-labelled key so the
# local flow Just Works; prod MUST supply its own via TP_SESSION_SECRET — a
# hardcoded key in the public tree lets anyone forge a signed session cookie and
# impersonate any account. check_prod_config() fails closed if it is unset.
_DEV_SESSION_SECRET = "dev-only-insecure-DO-NOT-USE-IN-PROD"
SESSION_SECRET = os.environ.get("TP_SESSION_SECRET") or ("" if IS_PROD else _DEV_SESSION_SECRET)

# Who may drive scheduling rounds (/admin/run-round). In dev any logged-in user
# may; in prod the actor's email must be in this allow-list.
ADMIN_EMAILS = frozenset(
    e.strip().lower() for e in os.environ.get("TP_ADMIN_EMAILS", "").split(",") if e.strip())


def check_prod_config():
    """Fail closed on an unsafe public deploy. Called once at app startup; a
    no-op in dev. Keeps the convenient dev defaults from silently shipping."""
    if not IS_PROD:
        return
    problems = []
    if not SESSION_SECRET:
        problems.append("TP_SESSION_SECRET must be set (session cookies are signed with it; "
                        "a known key lets anyone forge a login)")
    if SANDBOX_BACKEND != "gvisor":
        problems.append("TP_SANDBOX must be 'gvisor' (the subprocess sandbox is NOT an "
                        "isolation boundary for untrusted code)")
    if L2A_CMD and not L2A_FENCE:
        problems.append("TP_L2A_FENCE must not be 'off' (without the fence a player's C++ bot "
                        "is compiled and run with nothing around it)")
    if problems:
        raise RuntimeError("refusing to start with TP_ENV=prod — unsafe config:\n  - "
                           + "\n  - ".join(problems))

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
#
# The metered league needs Python 3.12 or newer. Before 3.12 the meter is built
# on sys.settrace, and the interpreter switches tracing off at the very moment
# a dropped object is cleaned up. A strategy can do its thinking there
# (`x = Thing(); x = None` with a __del__) and none of it is billed. Nothing
# inside the process can change that; 3.12's sys.monitoring does not have the
# problem. So on an older Python there is no metered league at all
# (docs/sandbox-metering-design.md, D-S9). The sandbox must run the same Python.
METERED_LEAGUE_OK = sys.version_info >= (3, 12)

# The L2a league (docs/l2a-league-design.md): real-time matches between C++
# bots, on a machine set up for it. It exists only where it is switched on, by
# giving the command that reaches engine/tools/l2a_host.py on that machine:
#   TP_L2A_CMD="python3 /srv/tp/engine/tools/l2a_host.py"              this machine
#   TP_L2A_CMD="ssh tp@jetson python3 tp/engine/tools/l2a_host.py"     another one
# A bot's source goes there on stdin. A match's seed is drawn there and comes
# back only with the result: the arena never holds the seed of a running match.
L2A_CMD = shlex.split(os.environ.get("TP_L2A_CMD", ""))
# Bots are compiled and run inside the fence (docs/l2a-fence-design.md). "off"
# is for our own bots on a machine that has no fence, a Mac; prod refuses it.
L2A_FENCE = os.environ.get("TP_L2A_FENCE", "on").strip().lower() not in ("off", "0", "no", "false")
L2A_TICKS = int(os.environ.get("TP_L2A_TICKS", "20000"))            # match length in ticks
L2A_TICK_NS = int(os.environ.get("TP_L2A_TICK_NS", "1000000"))      # real time between two ticks
# The most messages one seat may send a second, house bots included. It has to
# leave the house market maker room: about 6,000 a second at 1 ms ticks.
L2A_MAX_MSGS_PER_SEC = int(os.environ.get("TP_L2A_MAX_MSGS_PER_SEC", "10000"))


def _cores(name):
    return [int(c) for c in os.environ.get(name, "").split(",") if c.strip()]


def _core(name):
    raw = os.environ.get(name, "").strip()
    return int(raw) if raw else None


# One core per player. Equal bots do not get equal cores (core 3 beats core 2
# about 55 to 45 on the Jetson), so the players of a round rotate through them.
L2A_BOT_CORES = _cores("TP_L2A_BOT_CORES")
L2A_WATCH_CORE = _core("TP_L2A_WATCH_CORE")       # the thread that decides who was first
L2A_MATCH_CORE = _core("TP_L2A_MATCH_CORE")       # the thread that matches; it may be a slower core
L2A_PLAYERS_PER_MATCH = int(os.environ.get("TP_L2A_PLAYERS_PER_MATCH", str(len(L2A_BOT_CORES) or 2)))

LEAGUES = (("l0", "l1m") if METERED_LEAGUE_OK else ("l0",)) + (("l2a",) if L2A_CMD else ())
DEFAULT_LEAGUE = "l0"
# What a league's players hand in: a Python strategy, or the C++ source of a
# bot. One of each may compete per player.
LEAGUE_KIND = {"l0": "py", "l1m": "py", "l2a": "cpp"}
KINDS = ("py", "cpp") if L2A_CMD else ("py",)


def leagues_of(kind):
    return tuple(lg for lg in LEAGUES if LEAGUE_KIND[lg] == kind)


# How much of the book players are shown (docs/data-levels-design.md): 1 = the
# best bid and ask, 2 = every price (what the arena always gave), 3 = every
# resting order as well. A season knob: results at different levels are not
# comparable. TP_DATA_LEVEL sets it for every league, TP_DATA_LEVEL_<LEAGUE>
# (TP_DATA_LEVEL_L1M) for one. One strategy plays every league, so leagues at
# different levels need strategies that handle each (config.data_level).
def _data_level(name, default):
    raw = os.environ.get(name, "").strip()
    if not raw:
        return default
    if raw not in ("1", "2", "3"):
        raise RuntimeError(f"{name} must be 1, 2 or 3, not {raw!r}")
    return int(raw)


def _unknown_level_settings(names):
    """Settings that look like a league's data level but name no league
    (TP_DATA_LEVEL_L1 for TP_DATA_LEVEL_L1M). The metered league counts as known
    on every Python, also where it cannot run."""
    known = {"TP_DATA_LEVEL_L0", "TP_DATA_LEVEL_L1M", "TP_DATA_LEVEL_L2A"}
    return sorted(n for n in names if n.startswith("TP_DATA_LEVEL_") and n not in known)


if _unknown_level_settings(os.environ):
    raise RuntimeError("no such league: " + ", ".join(_unknown_level_settings(os.environ))
                       + " (the leagues are L0, L1M and L2A)")
DATA_LEVEL = _data_level("TP_DATA_LEVEL", 2)
DATA_LEVELS = {lg: _data_level(f"TP_DATA_LEVEL_{lg.upper()}", DATA_LEVEL) for lg in LEAGUES}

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
