"""Tier L1 Phase C — metered compute. Run: python kit/tests/test_metering.py

The tiers-spec acceptance: two runs -> identical tape hash; tighter code ->
lower latency -> better P&L. Both proven here through the in-proc meter (the
sandbox host runs the identical algorithm; counts are environment-canonical).
"""
import sys

from tradingplayground import (L1Config, OpcodeMeter, Side, Strategy,
                               default_config, run_l1_match)

_fail = 0
def check(cond, msg):
    global _fail
    print(f"  {'ok  ' if cond else 'FAIL'}  {msg}")
    if not cond:
        _fail += 1


class TightTaker(Strategy):
    """Signal-taker, minimal work: lifts a stale ask / hits a stale bid."""

    def on_md(self, obs):
        if obs.asks and obs.asks[0][0] < obs.signal:
            self.market(Side.BUY, 5)
        elif obs.bids and obs.bids[0][0] > obs.signal:
            self.market(Side.SELL, 5)


class WastefulTaker(TightTaker):
    """Same decisions, plus a pointless burn — the meter should price it."""

    def on_md(self, obs):
        n = 0
        for _ in range(5000):
            n += 1
        super().on_md(obs)


def _cfg(seed):
    c = default_config(seed)
    c.num_steps = 1500
    c.signal_sigma = 0      # isolate latency as the only edge (B4's trick)
    c.shock_sigma = 120     # fair moves exceed the house spread -> picks exist
    c.position_limit = 1000
    return c


def _l1():
    l1 = L1Config()
    # House bots refresh 50 us after a tick: tight (~a few us metered) beats
    # the refresh and picks off; wasteful (~150 us metered) crosses fresh quotes.
    l1.default_compute_latency_ns = 50_000
    return l1


def test_meter_counts_work():
    m = OpcodeMeter(ns_per_opcode=10, ns_per_c_call=50)

    def small():
        return sum(range(10))

    def big():
        t = 0
        for i in range(1000):
            t += i
        return t

    m.measure(small)
    small_ops, small_calls = m.opcodes, m.c_calls
    small_cost = m.cost_ns
    m.measure(big)
    check(small_ops > 0 and small_calls > 0, "meter counts opcodes and C calls")
    check(m.opcodes > small_ops, "more work -> more opcodes")
    check(small_cost == small_ops * 10 + small_calls * 50, "cost_ns formula")
    m.measure(small)
    check(m.opcodes == small_ops and m.c_calls == small_calls,
          "same code -> identical counts (deterministic)")


def test_metered_match_is_reproducible():
    a = run_l1_match(TightTaker, seed=7, steps=0, config=_cfg(7), l1=_l1(), metered=True)
    b = run_l1_match(TightTaker, seed=7, steps=0, config=_cfg(7), l1=_l1(), metered=True)
    check(a.log_hash != 0, "metered match produces a real hash")
    check(a.log_hash == b.log_hash,
          f"metered match is run-to-run identical ({a.log_hash})")


def test_tighter_code_wins():
    tight = run_l1_match(TightTaker, seed=11, steps=0, config=_cfg(11), l1=_l1(),
                         metered=True)
    waste = run_l1_match(WastefulTaker, seed=11, steps=0, config=_cfg(11), l1=_l1(),
                         metered=True)
    print(f"        tight pnl={tight.pnl}  wasteful pnl={waste.pnl}")
    check(tight.pnl > waste.pnl, "tighter code -> lower latency -> better P&L")
    check(tight.pnl > 0, "the tight taker genuinely picks off stale quotes")


def main():
    for fn in (test_meter_counts_work, test_metered_match_is_reproducible,
               test_tighter_code_wins):
        print(fn.__name__)
        fn()
    print(f"\n{'PASS' if _fail == 0 else f'FAIL ({_fail})'}")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
