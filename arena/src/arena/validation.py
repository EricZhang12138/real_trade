"""Upload validation — always runs the untrusted code *in the sandbox*.

Probes load + one step against a synthetic book: the strategy must load, define
a Strategy, and return a well-formed action within the per-step budget, without
raising.
"""
import os
import tempfile

from .config import SANDBOX_BACKEND, STEP_TIMEOUT_S
from .sandbox import get_sandbox

# One resting order of the strategy's own and one public trade, so code that
# reads their fields is exercised: [id, side, px, qty] and [seq, px, qty, aggressor].
_SYNTHETIC_OBS = {
    "step": 0, "steps_remaining": 9, "position": 0, "cash": 0,
    "bids": [[9990, 5], [9980, 5]], "asks": [[10010, 5]],
    "own_orders": [[1, 0, 9980, 5]], "recent_trades": [[7, 10010, 3, 0]],
}


def validate_file(path, sandbox=None):
    sb = sandbox or get_sandbox(SANDBOX_BACKEND, step_timeout=STEP_TIMEOUT_S)
    proc = sb.spawn(path)
    try:
        proc.send({"type": "start", "rng_seed": 1, "agent_id": 0,
                   "config": {"num_steps": 10, "position_limit": 100, "mu": 10000}})
        proc.send({"type": "step", "obs": _SYNTHETIC_OBS})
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


def validate_code(code, sandbox=None):
    fd, path = tempfile.mkstemp(suffix=".py")
    os.close(fd)
    try:
        with open(path, "w") as f:
            f.write(code)
        return validate_file(path, sandbox)
    finally:
        os.unlink(path)
