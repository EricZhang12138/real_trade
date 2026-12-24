"""Kit tests — zero external deps. Run: python kit/tests/test_kit.py

Covers the binding, determinism carried through Python, graceful strategy
errors, what a strategy is and is not shown, and the done-when proxy (the
example makes money in a market where nobody is told the price).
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
    check(r.field == 7, "a full match runs with 7 participants (6 house bots + you)")
    check(r.pnl == 0 and r.position == 0, "a do-nothing strategy never trades")


class Looker(Strategy):
    """Posts one quote each side and records what a strategy can see."""

    def on_start(self, config):
        self.config_fields = [n for n in dir(config) if not n.startswith("_")]
        self.obs_fields = self.trade_fields = None
        self.own_top = self.others_ok = 0
        self.seqs = []

    def on_step(self, obs):
        if self.obs_fields is None:
            self.obs_fields = [n for n in dir(obs) if not n.startswith("_")]
        for t in obs.recent_trades:
            if self.trade_fields is None:
                self.trade_fields = [n for n in dir(t) if not n.startswith("_")]
            if not self.seqs or t.seq > self.seqs[-1]:
                self.seqs.append(t.seq)
        mine = {(o.side, o.px) for o in obs.own_orders}
        if (Side.BUY, obs.best_bid) in mine and obs.others_bid is not None:
            self.own_top += 1                       # my bid is the best bid...
            self.others_ok += obs.others_bid < obs.best_bid   # ...and others_bid looks past it
        for o in obs.own_orders:
            self.cancel(o.id)
        if obs.others_bid is not None:
            self.limit(Side.BUY, obs.others_bid + 1, 1)       # one tick better than everyone else


def test_what_a_strategy_sees():
    s = Looker()
    run_match(s, seed=3, steps=400)
    told = set(s.obs_fields) | set(s.trade_fields or []) | set(s.config_fields)
    check(not ({"signal", "fair", "signal_sigma"} & told),
          "no price signal anywhere in what a strategy is given")
    check(not ({"buyer", "seller", "maker", "taker"} & set(s.trade_fields)),
          f"trades are anonymous ({sorted(s.trade_fields)})")
    check({"px", "qty", "aggressor", "seq"} <= set(s.trade_fields),
          "a trade shows price, size, which side crossed, and a sequence number")
    check(len(s.seqs) > 100, "trades carry increasing sequence numbers")
    check(s.own_top > 30 and s.others_ok == s.own_top,
          f"others_bid ignores your own quote ({s.others_ok}/{s.own_top} steps)")


def test_determinism_through_python():
    a = run_match(load_example(), seed=42, steps=2000)
    b = run_match(load_example(), seed=42, steps=2000)
    check(a.log_hash == b.log_hash, f"same seed -> identical log_hash ({a.log_hash})")
    c = run_match(load_example(), seed=43, steps=2000)
    check(a.log_hash != c.log_hash, "different seed -> different log_hash")


def test_errors_are_graceful():
    r = run_match(Boom, seed=1, steps=200)   # should not raise; strategy just does nothing
    check(r.pnl == 0, "a strategy that always raises is handled (no trades, no crash)")


def test_example_makes_money():
    MarketMaker = load_example()
    N = 30
    pnls = [run_match(MarketMaker, seed=7000 + s, steps=2000).pnl for s in range(N)]
    mean = statistics.mean(pnls)
    profitable = sum(p > 0 for p in pnls) / N
    print(f"    example over {N} seeds: mean={mean:.0f} worst={min(pnls)} profitable={profitable:.0%}")
    check(mean > 0, "example has positive mean pnl")
    check(profitable >= 0.85, "example is profitable in >=85% of matches")


def test_too_tight_gets_picked_off():
    # Nobody is told the price, but the informed house traders know it: a quote
    # on the wrong side of it is the one they trade with.
    MarketMaker = load_example()
    N = 10
    tight = statistics.mean(run_match(MarketMaker(half_spread=10), seed=7000 + s, steps=2000).pnl
                            for s in range(N))
    usual = statistics.mean(run_match(MarketMaker(), seed=7000 + s, steps=2000).pnl for s in range(N))
    print(f"    half_spread 10: mean={tight:.0f}   half_spread 25: mean={usual:.0f}")
    check(tight < 0 < usual, "quoting too tight loses money to the informed traders")


def test_standings_tell_the_story():
    # Informed traders profit, noise traders pay: that is where the money comes from.
    informed = noise = 0
    for s in range(10):
        for o in run_match(DoNothing, seed=7000 + s, steps=2000).standings:
            informed += o.pnl if o.name.startswith("informed") else 0
            noise += o.pnl if o.name.startswith("noise") else 0
    check(informed > 0 > noise, f"informed traders earn ({informed // 10}/match), noise traders pay ({noise // 10}/match)")


def main():
    for t in (test_binding_smoke, test_what_a_strategy_sees, test_determinism_through_python,
              test_errors_are_graceful, test_example_makes_money,
              test_too_tight_gets_picked_off, test_standings_tell_the_story):
        print(t.__name__)
        t()
    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
