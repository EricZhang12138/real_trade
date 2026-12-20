"""Parity: a strategy run out-of-process (sandboxed) must reproduce the
in-process match exactly (identical log_hash). This validates the bridge and
the ported RNG. Run: PYTHONPATH=arena/src python arena/tests/test_parity.py
"""
import importlib.util
import pathlib
import sys

from tradingplayground import run_match, default_config
from arena.worker import run_one_match
from arena.sandbox import SubprocessSandbox

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
MM = ROOT / "kit" / "examples" / "example_strategy.py"
RNG = HERE / "rng_strategy.py"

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


def _out_hash(path, seed, steps):
    sb = SubprocessSandbox(step_timeout=30)
    return run_one_match([("you", str(path))], _cfg(seed, steps), sb).log_hash


def test_mm_parity():
    MarketMaker = _load(MM, "MarketMaker")
    for seed in (1, 42, 777):
        ih = run_match(MarketMaker, seed=seed, steps=1500).log_hash
        oh = _out_hash(MM, seed, 1500)
        check(ih == oh, f"MarketMaker parity seed={seed}  in={ih} out={oh}")


def test_rng_parity():
    RandomTaker = _load(RNG, "RandomTaker")
    for seed in (3, 99):
        ih = run_match(RandomTaker, seed=seed, steps=1500).log_hash
        oh = _out_hash(RNG, seed, 1500)
        check(ih == oh, f"RandomTaker (uses rng) parity seed={seed}  in={ih} out={oh}")


def main():
    print("test_mm_parity"); test_mm_parity()
    print("test_rng_parity"); test_rng_parity()
    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
