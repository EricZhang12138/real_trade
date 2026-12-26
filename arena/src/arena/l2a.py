"""The arena's side of the L2a league (docs/l2a-league-design.md).

A C++ bot is compiled and played on the machine set up for it. The arena
reaches that machine through one command (config.L2A_CMD, which runs
engine/tools/l2a_host.py there). A bot's source goes over on stdin, never on a
command line. The seed of a match is drawn over there and comes back only with
the result, when the match is over.
"""
import json
import subprocess
from types import SimpleNamespace

from .config import (L2A_CMD, L2A_FENCE, L2A_MATCH_CORE, L2A_MAX_MSGS_PER_SEC, L2A_TICK_NS, L2A_TICKS,
                     L2A_WATCH_CORE)

MAX_SOURCE = 256 * 1024       # bytes; the machine checks again
BUILD_TIMEOUT_S = 180


def _call(what, payload, timeout):
    """One call to the L2a machine: (its one line of JSON, the bytes after it)."""
    cmd = L2A_CMD + [what] + ([] if L2A_FENCE else ["--no-fence"])
    p = subprocess.run(cmd, input=payload, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout)
    head, _, rest = p.stdout.partition(b"\n")
    try:
        return json.loads(head), rest
    except ValueError:
        raise RuntimeError("the L2a machine did not answer: "
                           + p.stderr.decode("utf-8", "replace")[-200:].strip()) from None


def check_source(code):
    """(ok, reason): does this source build into a bot? It is compiled, not run."""
    if not L2A_CMD:
        return False, "this arena has no L2a league"
    raw = code.encode("utf-8", "replace")
    if len(raw) > MAX_SOURCE:
        return False, f"the source is longer than {MAX_SOURCE} bytes"
    try:
        # A compile waits its turn while a match is being played over there.
        r, _ = _call("build", raw, BUILD_TIMEOUT_S + L2A_TICKS * L2A_TICK_NS / 1e9)
    except (OSError, subprocess.TimeoutExpired, RuntimeError) as e:
        return False, f"it could not be compiled just now: {e}"
    if r.get("ok") and L2A_FENCE and not r.get("fenced"):
        return False, "it was compiled without the fence, which this arena does not allow"
    return (True, "ok") if r.get("ok") else (False, str(r.get("said", "it does not compile"))[:1500])


def run_match(players, data_level, bot_cores=()):
    """players: [(name, source)]. Returns (the result as a dict, the log as bytes)."""
    job = {"bots": [{"name": n, "source": src} for n, src in players],
           "ticks": L2A_TICKS, "interval_ns": L2A_TICK_NS, "data_level": data_level,
           "max_msgs_per_sec": L2A_MAX_MSGS_PER_SEC, "bot_cores": list(bot_cores),
           "watch_core": L2A_WATCH_CORE, "match_core": L2A_MATCH_CORE}
    seconds = L2A_TICKS * L2A_TICK_NS / 1e9
    return _call("match", json.dumps(job).encode(), seconds + 180 + BUILD_TIMEOUT_S * len(players))


def as_result(r):
    """The match program's answer in the shape the scheduler and the scoring
    use for the other leagues."""
    outcomes = [SimpleNamespace(id=o["seat"], name=o["name"], position=o["position"], cash=o["cash"],
                                pnl=o["pnl"], rank=o["rank"], maker_volume=o["maker_volume"],
                                spread_earned=o["spread_earned"])
                for o in r["outcomes"]]
    return SimpleNamespace(final_fair=r["final_fair"], log_hash=r["log_hash"], outcomes=outcomes)


def seat_note(o):
    """What went wrong for a player's seat, if anything, for the match page."""
    if not o.get("joined", True):
        return "its bot did not join the match"
    if o.get("ring_faults"):
        return "its bot wrote where only the ring buffer's own code should"
    if o.get("left", "ok") != "ok":
        return f"its bot {o['left']}"
    if o.get("waiting"):
        return f"{o['waiting']} of its messages were still waiting when the match ended: it sent faster than the cap lets through"
    return ""
