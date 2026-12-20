"""Kit tests — zero external deps. Run: python kit/tests/test_kit.py

Covers the binding, determinism carried through Python, graceful strategy
errors, and the done-when proxy (the example beats the house bots).
"""
import importlib.util
import pathlib
import statistics
import sys

from tradingplayground import Strategy, Side, run_match

HERE = pathlib.Path(__file__).resolve().parent
EXAMPLE = HERE.parent / "examples" / "example_strategy.py"

_fail = 0
def check(cond, msg):
    global _fail
    print(f"  {'ok  ' if cond else 'FAIL'}  {msg}")
    if not cond:
        _fail += 1


class DoNothing(Strategy):
    def on_step(self, obs):
        pass


class Boom(Strategy):
    def on_step(self, obs):
        raise ValueError("oops")


def load_example():
    spec = importlib.util.spec_from_file_location("example_strategy", EXAMPLE)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.MarketMaker


def test_binding_smoke():
    r = run_match(DoNothing, seed=1, steps=500)
    check(r.field == 5, "a full match runs with 5 participants")
    check(r.pnl == 0 and r.position == 0, "a do-nothing strategy never trades")


def test_determinism_through_python():
    a = run_match(load_example(), seed=42, steps=2000)
    b = run_match(load_example(), seed=42, steps=2000)
    check(a.log_hash == b.log_hash, f"same seed -> identical log_hash ({a.log_hash})")
    c = run_match(load_example(), seed=43, steps=2000)
    check(a.log_hash != c.log_hash, "different seed -> different log_hash")


def test_errors_are_graceful():
    r = run_match(Boom, seed=1, steps=200)   # should not raise; strategy just does nothing
    check(r.pnl == 0, "a strategy that always raises is handled (no trades, no crash)")


def test_example_beats_bots():
    MarketMaker = load_example()
    pnls, wins = [], 0
    N = 30
    for s in range(N):
        r = run_match(MarketMaker, seed=7000 + s, steps=2000)
        pnls.append(r.pnl)
        wins += (r.rank == 1)
    mean = statistics.mean(pnls)
    profitable = sum(p > 0 for p in pnls) / N
    winrate = wins / N
    print(f"    example over {N} seeds: mean={mean:.0f} profitable={profitable:.0%} winrate={winrate:.0%}")
    check(mean > 0, "example has positive mean pnl")
    check(profitable >= 0.85, "example is profitable in >=85% of matches")
    check(winrate >= 0.30, "example ranks #1 (beats the house MM) in >=30% of matches")


def main():
    for t in (test_binding_smoke, test_determinism_through_python,
              test_errors_are_graceful, test_example_beats_bots):
        print(t.__name__)
        t()
    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
