"""Backtest an uploaded strategy against the house bots — in the sandbox.

Same engine path a real match uses (`worker.run_one_match` through the sandbox),
but with a single player + the house bots, repeated over K seeds. It's the hosted
equivalent of the kit's `tp-run --matches K`: untrusted code still never runs in
the web process, so the owner can measure a strategy before competing with it.
"""
import os
import statistics
import tempfile

from .config import SANDBOX_BACKEND, STEP_BUDGET_MS, STEP_TIMEOUT_S
from .sandbox import get_sandbox
from .scheduler import build_match_config
from .worker import run_one_match

PLAYER_NAME = "you"


def backtest_code(code, seeds=5, steps=1000, sandbox=None):
    """Run ``code`` solo vs the house bots over ``seeds`` seeds (1..seeds).

    Returns a summary dict: ``ok``, ``runs`` (per-seed), and aggregates
    (mean/median/worst pnl, profitable fraction, field size).
    """
    sb = sandbox or get_sandbox(SANDBOX_BACKEND, step_timeout=STEP_TIMEOUT_S)
    fd, path = tempfile.mkstemp(suffix=".py")
    os.close(fd)
    try:
        with open(path, "w") as f:
            f.write(code)
        runs = []
        for i in range(seeds):
            seed = 1 + i
            cfg = build_match_config(seed, steps)
            try:
                res = run_one_match([(PLAYER_NAME, path)], cfg, sb,
                                    out_path="", budget_ms=STEP_BUDGET_MS)
            except Exception:
                continue                               # a bad seed shouldn't sink the batch
            me = next((o for o in res.outcomes if o.name == PLAYER_NAME), None)
            if me is None:
                continue
            runs.append({"seed": seed, "pnl": me.pnl, "rank": me.rank,
                         "field": len(res.outcomes), "position": me.position})
        return _summarize(runs)
    finally:
        os.unlink(path)


def _summarize(runs):
    if not runs:
        return {"ok": False, "runs": [], "error": "no match completed"}
    pnls = [r["pnl"] for r in runs]
    # No "win rate": the informed house traders know the real price and usually
    # finish first, so rank 1 is not the yardstick for a strategy. Profit is.
    return {
        "ok": True,
        "runs": runs,
        "matches": len(runs),
        "field": runs[0]["field"],
        "mean_pnl": statistics.mean(pnls),
        "median_pnl": statistics.median(pnls),
        "worst_pnl": min(pnls),
        "profitable": sum(p > 0 for p in pnls) / len(runs),
    }
