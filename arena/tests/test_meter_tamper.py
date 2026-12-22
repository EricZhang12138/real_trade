"""D-C5 — tamper-resistant metering. Three adversarial claims:

  1. forging `_meter`/`_last_cost_ns` attributes is INERT: a forger produces a
     bit-identical match hash to its clean twin (the host never reads them);
  2. killing the counting hooks mid-step trips the meter and forfeits the
     match (no orders ever reach the book);
  3. honest metering still works after the hardening (cost flows, hash real).

Run: PYTHONPATH=arena/src python arena/tests/test_meter_tamper.py
"""
import os
import sys
import tempfile

os.environ["TP_DATA"] = tempfile.mkdtemp(prefix="tp_tamper_test_")  # before arena.config import

import pathlib                                      # noqa: E402

from tradingplayground import default_config        # noqa: E402
from arena.worker import run_one_l1_match           # noqa: E402
from arena.sandbox import SubprocessSandbox         # noqa: E402

_fail = 0
def check(c, m):
    global _fail
    print(f"  {'ok  ' if c else 'FAIL'}  {m}")
    _fail += 0 if c else 1


CLEAN = """from tradingplayground import Strategy, Side
class S(Strategy):
    def on_md(self, obs):
        ba, bb = obs.best_ask, obs.best_bid
        if ba is not None and ba < obs.signal:
            self.market(Side.BUY, 3)
        elif bb is not None and bb > obs.signal:
            self.market(Side.SELL, 3)
"""

# Same on_md bytecode as CLEAN; tries to forge the metering state in on_start
# (unmetered, so the attempt itself costs nothing — the strongest version of
# the attack). With a host-owned meter these attributes are simply never read.
FORGER = """from tradingplayground import Strategy, Side
class FakeMeter:
    cost_ns = 0
    opcodes = 1
    c_calls = 0
    poisoned = ""
    def measure(self, fn, *a):
        return fn(*a)
class S(Strategy):
    def on_start(self, config):
        self._meter = FakeMeter()
        self._last_cost_ns = 0
    def on_md(self, obs):
        ba, bb = obs.best_ask, obs.best_bid
        if ba is not None and ba < obs.signal:
            self.market(Side.BUY, 3)
        elif bb is not None and bb > obs.signal:
            self.market(Side.SELL, 3)
"""

# Kills the counting hooks from inside the measured call (both interpreter
# generations), then trades aggressively "for free".
HOOK_KILLER = """import sys
from tradingplayground import Strategy, Side
class S(Strategy):
    def on_md(self, obs):
        if hasattr(sys, "monitoring"):
            sys.monitoring.set_events(sys.monitoring.PROFILER_ID, 0)
        else:
            sys.settrace(None)
        ba, bb = obs.best_ask, obs.best_bid
        if ba is not None and ba < obs.signal:
            self.market(Side.BUY, 3)
        elif bb is not None and bb > obs.signal:
            self.market(Side.SELL, 3)
"""

# D-C5 regression: the exception-traceback FRAME WALK — reaches the host meter
# with NO forbidden call (no sys._getframe, no gc), then forges a near-zero cost
# by freezing counting + overwriting the counters. This is the pure-Python
# bypass the audit reproduced end-to-end; the __slots__ write-barrier +
# meter-as-argument tripwire must forfeit it on every interpreter generation.
TRACEBACK_WALKER = """from tradingplayground import Strategy, Side
class S(Strategy):
    def on_md(self, obs):
        try:
            raise ValueError("walk")
        except ValueError as e:
            f = e.__traceback__.tb_frame
            while f is not None:
                cand = f.f_locals.get("self")
                # identify the meter by the counting state it actually carries
                if cand is not None and hasattr(cand, "opcodes") \\
                        and hasattr(cand, "c_calls") and hasattr(cand, "cost_ns"):
                    try: cand._closing = True     # old freeze trick (slot removed -> inert)
                    except Exception: pass
                    try: cand.opcodes = 2         # forge the count
                    except Exception: pass
                    try: cand.c_calls = 0
                    except Exception: pass
                    break
                f = f.f_back
        # ...then "trade for free"
        self.market(Side.BUY, 3)
"""

# D-C5 regression: clear the monitoring tool mid-step (3.12+). This entry point
# was NOT in the hand-enumerated forbidden set; deriving _FORBIDDEN from the
# live sys.monitoring API must now catch it. (Below 3.12 there is no monitoring
# tool to clear, so the attack is a no-op there — asserted conditionally.)
MONITORING_CLEARER = """import sys
from tradingplayground import Strategy, Side
class S(Strategy):
    def on_md(self, obs):
        try:
            sys.monitoring.clear_tool_id(sys.monitoring.PROFILER_ID)
        except Exception:
            pass
        self.market(Side.BUY, 3)
"""


def _write(code, name):
    p = pathlib.Path(os.environ["TP_DATA"]) / f"{name}.py"
    p.write_text(code)
    return str(p)


def _cfg(seed):
    c = default_config(seed)
    c.num_steps = 400
    c.signal_sigma = 0
    c.shock_sigma = 120
    c.position_limit = 1000
    return c


def main():
    import tradingplayground._core as _core
    # House refresh pinned well above an honest taker's metered cost so the
    # "honest strategy trades" claims never sit on a knife edge across CPython
    # versions (counts are version-canonical, so the edge moves).
    l1 = _core.L1Config()
    l1.default_compute_latency_ns = 400_000
    sb = SubprocessSandbox(step_timeout=30)
    clean = _write(CLEAN, "clean")
    forger = _write(FORGER, "forger")
    killer = _write(HOOK_KILLER, "killer")
    walker = _write(TRACEBACK_WALKER, "walker")
    clearer = _write(MONITORING_CLEARER, "clearer")

    print("test_attribute_forgery_is_inert")
    a = run_one_l1_match([("you", clean)], _cfg(21), sb, l1=l1, metered=True)
    b = run_one_l1_match([("you", forger)], _cfg(21), sb, l1=l1, metered=True)
    check(a.log_hash != 0, f"clean metered match has a real hash ({a.log_hash})")
    check(a.log_hash == b.log_hash,
          "forged _meter/_last_cost_ns produce a BIT-IDENTICAL match — the attack is inert")

    print("test_hook_killer_forfeits")
    res = run_one_l1_match([("clean", clean), ("cheat", killer)], _cfg(22), sb, l1=l1, metered=True)
    by_name = {o.name: o for o in res.outcomes}
    ch = by_name["cheat"]
    check(ch.position == 0 and ch.cash == 0,
          "the hook killer never trades — every step forfeited from the first tamper")
    cl = by_name["clean"]
    check(cl.position != 0 or cl.cash != 0, "the honest strategy in the same match still trades")

    print("test_traceback_frame_walk_forfeits")
    res = run_one_l1_match([("clean", clean), ("cheat", walker)], _cfg(23), sb, l1=l1, metered=True)
    by_name = {o.name: o for o in res.outcomes}
    ch = by_name["cheat"]
    check(ch.position == 0 and ch.cash == 0,
          "the traceback frame-walker never trades — the write-barrier/arg tripwire forfeits it")
    check(by_name["clean"].position != 0 or by_name["clean"].cash != 0,
          "the honest strategy in the same match still trades")

    print("test_monitoring_mutators_are_forbidden")
    # Structural check, version-robust: the forbidden set is derived from the
    # LIVE sys.monitoring API, so the state-mutating entry points the old hand
    # list missed are covered on whatever CPython runs — set_local_events and
    # restart_events (3.12+), clear_tool_id (3.14+). This is the fix's mechanism.
    import arena.host as _host
    mon = getattr(sys, "monitoring", None)
    if mon is not None:
        missed = [getattr(mon, n) for n in ("clear_tool_id", "set_local_events", "restart_events")
                  if hasattr(mon, n)]
        ver = f"{sys.version_info.major}.{sys.version_info.minor}"
        check(bool(missed) and all(f in _host._FORBIDDEN for f in missed),
              f"the monitoring mutators beyond the old hand list are in the derived "
              f"forbidden set ({len(missed)} present on {ver})")
    else:
        check(True, "no sys.monitoring below 3.12 — mutator-coverage check skipped")

    # Behavioral check: where clear_tool_id exists (3.14+) the clearer must
    # forfeit. Below that it's an AttributeError (inert), so there is no attack.
    if mon is not None and hasattr(mon, "clear_tool_id"):
        print("test_clear_tool_id_forfeits")
        res = run_one_l1_match([("clean", clean), ("cheat", clearer)], _cfg(24), sb, l1=l1, metered=True)
        by_name = {o.name: o for o in res.outcomes}
        ch = by_name["cheat"]
        check(ch.position == 0 and ch.cash == 0,
              "clear_tool_id (derived into the forbidden set) — the clearer forfeits")

    print("test_honest_path_unchanged")
    c2 = run_one_l1_match([("you", clean)], _cfg(21), sb, l1=l1, metered=True)
    check(c2.log_hash == a.log_hash, "honest metered match is still run-to-run reproducible")

    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
