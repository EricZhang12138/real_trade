"""Upload validation.

Two steps. First the source is read (never run) against the rules for what code
the arena accepts (tradingplayground.policy): a strategy shares a process with
the code that measures it, so it may not reach into the interpreter. Then the
code is run *in the sandbox*: load + one step against a synthetic book. The
strategy must load, define a Strategy, and return a well-formed action within
the per-step budget, without raising.
"""
import os
import tempfile

from tradingplayground import policy

from . import l2a
from .config import DATA_LEVELS, SANDBOX_BACKEND, STEP_TIMEOUT_S, leagues_of
from .sandbox import get_sandbox, write_source


# Order ids as a match shows them: large scrambled numbers, not 1, 2, 3
# (docs/order-numbers-design.md). A strategy that takes an id for a small number
# (a list index, say) must fail here, not in every match after it is accepted.
_OWN_ID, _BID_ID, _ASK_ID = 4311429374220246807, 3470331364491360012, 2079250979845041720


def _synthetic_obs(level):
    """One observation, as a match at this data level would send it. It has one
    resting order of the strategy's own and one public trade, so code that reads
    their fields is exercised: [id, side, px, qty] and [seq, px, qty, aggressor]."""
    obs = {
        "step": 0, "steps_remaining": 9, "position": 0, "cash": 0,
        "bids": [[9990, 5], [9980, 5]], "asks": [[10010, 5]],
        "own_orders": [[_OWN_ID, 0, 9980, 5]], "recent_trades": [[7, 10010, 3, 0]],
    }
    if level == 1:                                   # the best bid and ask only
        obs["bids"] = obs["bids"][:1]
    if level == 3:                                   # every order: [id, px, qty]
        obs["bid_orders"] = [[_BID_ID, 9990, 5], [_OWN_ID, 9980, 5]]
        obs["ask_orders"] = [[_ASK_ID, 10010, 5]]
    return obs


def validate_file(path, sandbox=None, levels=None):
    """(ok, reason). The strategy has to work at every data level a league of
    this arena plays at, because one strategy competes in every league."""
    sb = sandbox or get_sandbox(SANDBOX_BACKEND, step_timeout=STEP_TIMEOUT_S)
    levels = sorted(set(levels if levels is not None else (DATA_LEVELS[lg] for lg in leagues_of("py"))))
    for level in levels:
        ok, why = _validate_at(sb, path, level)
        if not ok:
            return False, why if len(levels) == 1 else f"{why} (at data level {level})"
    return True, "ok"


def _validate_at(sb, path, level):
    proc = sb.spawn(path)      # raises if the sandbox itself is broken: not the uploader's fault
    try:
        proc.send({"type": "start", "rng_seed": 1, "agent_id": 0,
                   "config": {"num_steps": 10, "position_limit": 100, "mu": 10000, "data_level": level}})
        proc.send({"type": "step", "obs": _synthetic_obs(level)})
        reply = proc.recv()
        if not isinstance(reply, dict) or "orders" not in reply:
            return False, "strategy did not return a valid action"
        if reply.get("error"):
            # In a match a step that raises is just skipped, so a strategy that
            # fails on every step would be accepted and then never trade.
            why = str(reply["error"])[:200].encode("utf-8", "replace").decode("utf-8")
            return False, f"strategy raised on its first step: {why}"
        return True, "ok"
    except TimeoutError:
        return False, "strategy exceeded the per-step time limit"
    except Exception as e:
        return False, f"strategy failed to load or run: {e}"
    finally:
        proc.close()


def check_source(code):
    """(ok, reason): may this source run in the arena at all? Reads, never runs."""
    ok, problems = policy.check(code)
    if ok:
        return True, "ok"
    more = f" (and {len(problems) - 3} more)" if len(problems) > 3 else ""
    return False, "this code is not allowed in the arena: " + "; ".join(problems[:3]) + more


def validate_strategy(code, kind, sandbox=None):
    """(ok, reason) for what a player hands in, of either kind. A C++ bot is
    compiled on the L2a machine, inside its fence, and not run."""
    return l2a.check_source(code) if kind == "cpp" else validate_code(code, sandbox)


def validate_code(code, sandbox=None):
    ok, why = check_source(code)
    if not ok:
        return False, why
    fd, path = tempfile.mkstemp(suffix=".py")
    os.close(fd)
    try:
        write_source(path, code)
        return validate_file(path, sandbox)
    finally:
        os.unlink(path)
