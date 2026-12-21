"""Tier L1 Phase C — metered compute through the sandbox.

The sandbox host is the canonical metering environment [D-C2], so the claims
here are about the sandboxed path itself (NOT in-proc parity — the shim and the
native types execute different bytecode for the same source, by design):

  1. a metered sandboxed match is run-to-run reproducible (identical log_hash);
  2. the meter actually bites — metered costs change arrivals vs the declared
     latency, and a wasteful strategy measurably loses vs its tight twin.

Run: PYTHONPATH=arena/src python arena/tests/test_metered_l1.py
"""
import pathlib
import sys

from tradingplayground import default_config
from arena.worker import run_one_l1_match
from arena.sandbox import SubprocessSandbox

HERE = pathlib.Path(__file__).resolve().parent
EVT = HERE / "l1_event_strategy.py"
TIGHT = HERE / "metered_tight_strategy.py"
WASTE = HERE / "metered_wasteful_strategy.py"

_fail = 0
def check(c, m):
    global _fail
    print(f"  {'ok  ' if c else 'FAIL'}  {m}")
    _fail += 0 if c else 1


def _cfg(seed, steps):
    c = default_config(seed)
    c.num_steps = steps
    c.signal_sigma = 0      # isolate latency as the only edge
    c.shock_sigma = 120     # fair moves exceed the house spread -> picks exist
    c.position_limit = 1000
    return c


def _run(path, seed, steps, metered, latency=0, l1=None):
    sb = SubprocessSandbox(step_timeout=30)
    return run_one_l1_match([("you", str(path))], _cfg(seed, steps), sb,
                            latencies=[latency], l1=l1, metered=metered)


def test_metered_sandbox_reproducible():
    for seed in (5, 42):
        a = _run(EVT, seed, 1000, metered=True)
        b = _run(EVT, seed, 1000, metered=True)
        check(a.log_hash != 0 and a.log_hash == b.log_hash,
              f"metered sandboxed match reproduces seed={seed}  hash={a.log_hash}")


def test_meter_changes_arrivals():
    declared = _run(EVT, 42, 1000, metered=None, latency=500)
    metered = _run(EVT, 42, 1000, metered=True, latency=500)
    check(declared.log_hash != metered.log_hash,
          "metered cost actually replaces the declared latency (hashes differ)")


def test_tighter_code_wins_sandboxed():
    import tradingplayground._core as _core
    l1 = _core.L1Config()
    l1.default_compute_latency_ns = 400_000   # house refresh: between the twins' costs
    tight = _run(TIGHT, 11, 1000, metered=True, l1=l1)
    waste = _run(WASTE, 11, 1000, metered=True, l1=l1)
    tp = next(o.pnl for o in tight.outcomes if o.name == "you")
    wp = next(o.pnl for o in waste.outcomes if o.name == "you")
    print(f"        tight pnl={tp}  wasteful pnl={wp}")
    check(tp > wp, "tighter code -> lower metered latency -> better P&L")
    check(tp > 0, "the tight taker genuinely picks off stale quotes")


def main():
    print("test_metered_sandbox_reproducible"); test_metered_sandbox_reproducible()
    print("test_meter_changes_arrivals"); test_meter_changes_arrivals()
    print("test_tighter_code_wins_sandboxed"); test_tighter_code_wins_sandboxed()
    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
