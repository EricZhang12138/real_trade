"""L1 parity: a strategy run out-of-process (sandboxed) must reproduce the
in-process Tier-L1 match exactly (identical log_hash) — same as the L0 parity
test, now over the virtual-time driver. Covers both an on_step strategy run
through the shim and a native on_md event strategy, each with a declared latency.

Run: PYTHONPATH=arena/src python arena/tests/test_parity_l1.py
"""
import importlib.util
import pathlib
import sys

from tradingplayground import run_l1_match, default_config
from arena.worker import run_one_l1_match
from arena.sandbox import SubprocessSandbox

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
MM = ROOT / "kit" / "examples" / "example_strategy.py"
EVT = HERE / "l1_event_strategy.py"
WAKE = HERE / "l1_wake_strategy.py"

_fail = 0
def check(c, m):
    global _fail
    print(f"  {'ok  ' if c else 'FAIL'}  {m}")
    _fail += 0 if c else 1


def _load(path, name):
    spec = importlib.util.spec_from_file_location("m_" + name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return getattr(mod, name)


def _cfg(seed, steps):
    c = default_config(seed)
    c.num_steps = steps
    return c


def _out_hash(path, seed, steps, latency):
    sb = SubprocessSandbox(step_timeout=30)
    return run_one_l1_match([("you", str(path))], _cfg(seed, steps), sb,
                            latencies=[latency]).log_hash


def test_l1_shim_parity():
    MarketMaker = _load(MM, "MarketMaker")
    for seed in (1, 42, 777):
        ih = run_l1_match(MarketMaker, seed=seed, steps=1200, latency_ns=500).log_hash
        oh = _out_hash(MM, seed, 1200, 500)
        check(ih != 0 and ih == oh, f"L1 on_step-shim parity seed={seed}  in={ih} out={oh}")


def test_l1_event_parity():
    EventTaker = _load(EVT, "EventTaker")
    for seed in (3, 99):
        ih = run_l1_match(EventTaker, seed=seed, steps=1200, latency_ns=300).log_hash
        oh = _out_hash(EVT, seed, 1200, 300)
        check(ih != 0 and ih == oh, f"L1 on_md-event parity seed={seed}  in={ih} out={oh}")


def test_l1_wake_parity():
    # on_trade / on_fill / on_reject: same events, same fields, same orders either side
    WakeMaker = _load(WAKE, "WakeMaker")
    for seed in (5, 123):
        ih = run_l1_match(WakeMaker, seed=seed, steps=1200, latency_ns=700).log_hash
        oh = _out_hash(WAKE, seed, 1200, 700)
        check(ih != 0 and ih == oh, f"L1 wake-up parity seed={seed}  in={ih} out={oh}")


def main():
    print("test_l1_shim_parity"); test_l1_shim_parity()
    print("test_l1_event_parity"); test_l1_event_parity()
    print("test_l1_wake_parity"); test_l1_wake_parity()
    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
