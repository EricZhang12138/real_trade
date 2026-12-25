"""Kit tests — zero external deps. Run: python kit/tests/test_kit.py

Covers the binding, determinism carried through Python, graceful strategy
errors, what a strategy is and is not shown, and the done-when proxy (the
example makes money in a market where nobody is told the price).
"""
import importlib.util
import json
import os
import pathlib
import statistics
import sys
import tempfile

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
        found = queued = smaller_first = 0
        for (_, _, bo, ao, own) in three:
            for oid, side, px, qty in own:
                found += (oid, px, qty) in (bo if side == Side.BUY else ao)
            for side_orders in (bo, ao):
                for (id1, px1, _), (id2, px2, _) in zip(side_orders, side_orders[1:]):
                    if px1 == px2:
                        queued += 1
                        smaller_first += id1 < id2
        mine = sum(len(own) for (_, _, _, _, own) in three)
        check(found == mine > 100, f"{name}, level 3: you find your own orders in it by their ids ({found}/{mine})")
        # The queue at a price is the order of the list. The ids do not say it:
        # they are scrambled, so the earlier order has the smaller id about half the time.
        check(queued > 50 and 0.2 < smaller_first / queued < 0.8,
              f"{name}, level 3: the place in a queue is the place in the list, not the id "
              f"(the earlier order has the smaller id in {smaller_first} of {queued} pairs)")
        check(type(three[-1][2]) is tuple and all(type(o) is tuple for o in three[-1][2]),
              f"{name}, level 3: the orders are tuples, which cannot be changed in place")
    check(tp_run([str(EXAMPLE), "--steps", "200", "--data-level", "3"]) == 0, "tp-run takes --data-level")


class Numbers(Strategy):
    """Keeps a quote at the best bid and ask, takes the old ones down by the ids
    it was shown, and keeps every number it is shown on a trade or an order."""

    def on_start(self, config):
        self.seqs = []            # every trade number, in the order first met
        self.ids = []             # every id of an order of its own, in the order first met
        self.known = set()
        self.fill_ids = []
        self.most_own = 0

    def look(self, obs, trades=()):
        for t in list(obs.recent_trades) + list(trades):
            if not self.seqs or t.seq > self.seqs[-1]:
                self.seqs.append(t.seq)
        self.most_own = max(self.most_own, len(obs.own_orders))
        for o in obs.own_orders:
            if o.id not in self.known:
                self.known.add(o.id)
                self.ids.append(o.id)

    def on_step(self, obs):
        self.look(obs)
        for o in obs.own_orders:
            self.cancel(o.id)
        if obs.best_bid is not None and obs.best_ask is not None:
            self.limit(Side.BUY, obs.best_bid, 1)
            self.limit(Side.SELL, obs.best_ask, 1)

    def on_trade(self, obs, trades):
        self.look(obs, trades)

    def on_fill(self, obs, fills):
        self.fill_ids += [f.order_id for f in fills]


def _ups(numbers):
    """How often the next number is larger than the one before."""
    return sum(b > a for a, b in zip(numbers, numbers[1:])) / max(1, len(numbers) - 1)


def test_order_numbers_say_nothing():
    # docs/order-numbers-design.md: a trade shows a count of trades, an order a
    # scrambled id. Neither says anything about orders nobody else could see.
    for name, run in (("L0", run_match), ("L1", run_l1_match)):
        s = Numbers()
        run(s, seed=5, steps=1500)
        check(len(s.seqs) > 1000 and s.seqs == list(range(1, len(s.seqs) + 1)),
              f"{name}: trades are numbered 1, 2, 3, ... with nothing in between ({len(s.seqs)} trades)")
        check(len(s.ids) > 1000 and len(set(s.ids)) == len(s.ids) and all(10**9 < i < 2**62 for i in s.ids),
              f"{name}: an order id is a large number of its own, not a count (e.g. {s.ids[0]})")
        check(0.45 < _ups(s.ids) < 0.55,
              f"{name}: the next order's id is larger than the last one's {_ups(s.ids):.0%} of the time: no order in them")
        check(s.most_own <= 2, f"{name}: a cancel by the id you were shown takes the order down "
                               f"(never more than {s.most_own} resting)")
        if name == "L1":
            check(len(s.fill_ids) > 50 and all(10**9 < i < 2**62 for i in s.fill_ids)
                  and len(set(s.fill_ids) & s.known) > 10,
                  f"L1: a fill names the order by that same id ({len(set(s.fill_ids) & s.known)} of them known from own_orders)")


class Look(Strategy):
    """Only watches, and keeps every trade number it is shown."""

    def on_start(self, config):
        self.seen = set()

    def on_step(self, obs):
        self.seen.update(t.seq for t in obs.recent_trades)

    def on_trade(self, obs, trades):
        self.seen.update(t.seq for t in trades)


def test_the_attack_that_found_the_informed():
    # Found by an independent review on Dec 25, 2026. The core numbers orders and
    # trades on one clock, and `.seq` used to be that clock. A trade's taker then
    # had id seq - (trades before it) - 1, and the ids between two takers that
    # were not the market maker's six quotes were orders that left no other
    # trace: informed traders' orders, 200 of 202 of them.
    fd, out = tempfile.mkstemp(suffix=".jsonl")
    os.close(fd)
    s = Look()
    run_l1_match(s, seed=7001, steps=2000, out=out)
    truth = clock = 0
    for line in open(out):
        r = json.loads(line)
        if r.get("k") != "ap":
            continue
        clock += 1 + len(r["x"]) if r["op"] == 1 and not r["r"] else 0
        truth += r["op"] == 1 and not r["r"] and not r["x"] and r["ag"] in (4, 5)   # the two informed traders
    os.unlink(out)
    takers = sorted({seq - before - 1 for before, seq in enumerate(sorted(s.seen))})
    holes = sum((b - a - 1) % 6 for a, b in zip(takers, takers[1:]))
    print(f"    informed orders that left no trace: {truth}; found by the attack: {holes}")
    check(truth > 100, "the match has plenty of them")
    check(holes == 0, "and counting holes in the trade numbers finds none")
    check(max(s.seen) == len(s.seen) < clock,
          f"the numbers shown count trades ({len(s.seen)}), not the core's clock ({clock})")


class Probe(Strategy):
    """Rests one order far from the market at every tick and keeps the id it is
    given for it, and how many orders of others traded during each tick."""

    def on_start(self, config):
        self.ids = {}             # tick -> the id shown for the order sent at that tick
        self.traded = {}          # tick -> wake-ups for a trade during it: one for each order that traded
        self.sent_at = None

    def on_step(self, obs):
        mine = [o for o in obs.own_orders if o.px == 1]
        if self.sent_at is not None and mine:
            self.ids[self.sent_at] = mine[-1].id
        for o in mine:
            self.cancel(o.id)
        self.limit(Side.BUY, 1, 1)
        self.sent_at = obs.step
        self.traded.setdefault(obs.step, 0)

    def on_trade(self, obs, trades):
        self.traded[obs.step] = self.traded.get(obs.step, 0) + 1


def test_the_same_attack_through_order_ids():
    # The attack on the other number a player had, written by the review of the
    # fix (Dec 25, 2026). An order's id used to be the count of orders accepted
    # so far. So the gap between the ids of two orders of your own, less the
    # orders that traded in between, less the market maker's quotes (six at a
    # time), counted the orders that left no trace.
    fd, out = tempfile.mkstemp(suffix=".jsonl")
    os.close(fd)
    s = Probe()
    run_l1_match(s, seed=7001, steps=2000, out=out)
    accepted = unseen = 0
    real, unseen_before = [], []      # of each probe: its real id, informed orders without a trace since the last probe
    for line in open(out):
        r = json.loads(line)
        if r.get("k") != "ap" or r["op"] != 1 or r["r"]:
            continue
        accepted += 1                 # the core gives ids 1, 2, 3, ... to the orders it accepts
        if r["ag"] == 6:              # the player
            real.append(accepted)
            unseen_before.append(unseen)
            unseen = 0
        elif r["ag"] in (4, 5) and not r["x"]:
            unseen += 1
    os.unlink(out)
    ticks = sorted(s.traded)
    check(len(real) == len(ticks) == 2000, "every tick's probe was accepted, so the log names each one's real id")

    def attack(id_at):
        """(ticks it points at, of those rightly, ticks with something to find)."""
        said = right = there = 0
        for i in range(len(ticks) - 1):
            a, b = ticks[i], ticks[i + 1]
            if a not in id_at or b not in id_at:
                continue
            guess = (id_at[b] - id_at[a] - 1 - s.traded[a]) % 6
            truth = unseen_before[i + 1]
            said += guess > 0
            right += guess > 0 and truth > 0
            there += truth > 0
        return said, right, there

    said, right, there = attack({t: real[i] for i, t in enumerate(ticks)})      # the ids as they used to be shown
    print(f"    from the real ids (what players used to be shown): points at {said} ticks, {right} of them rightly; "
          f"{there} ticks had an informed order that left no trace")
    check(there > 100 and right > 0.9 * there and right > 0.8 * said,
          f"the attack works on the real ids: it finds {right} of {there}, and is right {right / max(1, said):.0%} of the time")
    n = len(ticks) - 2
    said, right, there = attack(s.ids)                                           # the ids as they are shown now
    print(f"    from the ids shown now: points at {said} ticks, {right} of them rightly "
          f"({right / max(1, said):.1%}; pointing at random would be right {there / n:.1%} of the time)")
    check(said > 1000 and right / said < 1.5 * there / n,
          "on the ids shown now it does no better than pointing at random")


class TriesSmallNumbers(Strategy):
    """Rests one order far from the market, then tries to take it down by every
    small number. Its real id is one of them."""

    def on_start(self, config):
        self.mine = None
        self.still_there = []

    def on_step(self, obs):
        ids = [o.id for o in obs.own_orders]
        if obs.step == 0:
            self.limit(Side.BUY, 1, 1)
        elif obs.step == 1:
            self.mine = ids[0] if ids else None
            for k in range(1, 1001):
                self.cancel(k)
        else:
            self.still_there.append(ids == [self.mine])


def test_a_cancel_by_a_small_number_finds_nothing():
    # If a cancel could find an order by its real id, a player could look for its
    # own orders' real ids this way, and those count the orders of everyone.
    for name, run in (("L0", run_match), ("L1", run_l1_match)):
        s = TriesSmallNumbers()
        run(s, seed=5, steps=40)
        check(s.mine is not None and s.mine > 10**9, f"{name}: the order rests, under a large id")
        check(len(s.still_there) == 38 and all(s.still_there),
              f"{name}: cancels by 1, 2, ..., 1000 leave it resting: a cancel finds an order by its shown id only")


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
    for t in (test_binding_smoke, test_what_a_strategy_sees, test_data_levels, test_order_numbers_say_nothing,
              test_the_attack_that_found_the_informed, test_the_same_attack_through_order_ids,
              test_a_cancel_by_a_small_number_finds_nothing, test_determinism_through_python,
              test_errors_are_graceful, test_example_makes_money,
              test_too_tight_gets_picked_off, test_standings_tell_the_story):
        print(t.__name__)
        t()
    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
