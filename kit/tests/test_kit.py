"""Kit tests — zero external deps. Run: python kit/tests/test_kit.py

Covers the binding, determinism carried through Python, graceful strategy
errors, what a strategy is and is not shown, and the done-when proxy (the
example makes money in a market where nobody is told the price).
"""
import importlib.util
import pathlib
import statistics
import sys

from tradingplayground import Strategy, Side, run_match, run_l1_match
from tradingplayground.cli import main as tp_run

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


class Watcher(Strategy):
    """Joins the best bid and ask, reading only the top of the book, so it plays
    the same match at every data level. Keeps what it was shown of the book."""

    def on_start(self, config):
        self.level = config.data_level
        self.seen = []

    def on_step(self, obs):
        self.seen.append((obs.bids, obs.asks, obs.bid_orders, obs.ask_orders,
                          [(o.id, o.side, o.px, o.qty_open) for o in obs.own_orders]))
        if obs.step % 3:
            return
        for o in obs.own_orders:
            self.cancel(o.id)
        if obs.best_bid is not None:
            self.limit(Side.BUY, obs.best_bid, 2)
        if obs.best_ask is not None:
            self.limit(Side.SELL, obs.best_ask, 2)


def _adds_up(orders, levels):
    """Do the orders of one side add up to its prices, in the same order?"""
    total = {}
    for _oid, px, qty in orders:
        total[px] = total.get(px, 0) + qty
    return list(total.items()) == list(levels)


def test_data_levels():
    # How much of the book you are shown: 1 = best bid and ask, 2 = every price,
    # 3 = every order (docs/data-levels-design.md).
    for name, run in (("L0", run_match), ("L1", run_l1_match)):
        w, hashes = {}, set()
        for level in (1, 2, 3):
            w[level] = Watcher()
            hashes.add(run(w[level], seed=11, steps=400, data_level=level).log_hash)
        one, two, three = w[1].seen, w[2].seen, w[3].seen
        check([w[k].level for k in (1, 2, 3)] == [1, 2, 3], f"{name}: config.data_level says which level it is")
        check(len(hashes) == 1 and len(one) == len(two) == len(three) == 400,
              f"{name}: the level changes what you are shown, not the match")
        check(all(b1 == b2[:1] and a1 == a2[:1] and bo is None and ao is None
                  for (b1, a1, bo, ao, _), (b2, a2, _, _, _) in zip(one, two)),
              f"{name}, level 1: the best bid and ask as level 2 has them, nothing else")
        check(all(bo is None and ao is None for (_, _, bo, ao, _) in two)
              and sum(len(b) > 1 for (b, _, _, _, _) in two) > 300,
              f"{name}, level 2: every price, and no order list (None, not empty)")
        check(all(b3 == b2 and a3 == a2 and _adds_up(bo, b3) and _adds_up(ao, a3)
                  for (b3, a3, bo, ao, _), (b2, a2, _, _, _) in zip(three, two)),
              f"{name}, level 3: the same prices, and orders that add up to them")
        found = queued = 0
        in_order = True
        for (_, _, bo, ao, own) in three:
            for oid, side, px, qty in own:
                found += (oid, px, qty) in (bo if side == Side.BUY else ao)
            for side_orders in (bo, ao):
                for (id1, px1, _), (id2, px2, _) in zip(side_orders, side_orders[1:]):
                    if px1 == px2:
                        queued += 1
                        in_order = in_order and id1 < id2
        mine = sum(len(own) for (_, _, _, _, own) in three)
        check(found == mine > 100, f"{name}, level 3: you find your own orders in it by their ids ({found}/{mine})")
        check(in_order and queued > 50,
              f"{name}, level 3: at one price the earlier order is first ({queued} pairs)")
    check(tp_run([str(EXAMPLE), "--steps", "200", "--data-level", "3"]) == 0, "tp-run takes --data-level")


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
    for t in (test_binding_smoke, test_what_a_strategy_sees, test_data_levels, test_determinism_through_python,
              test_errors_are_graceful, test_example_makes_money,
              test_too_tight_gets_picked_off, test_standings_tell_the_story):
        print(t.__name__)
        t()
    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
