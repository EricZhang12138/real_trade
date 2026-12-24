"""Example L1 strategy: a market maker that reacts to its own fills.

On every tick it quotes both sides around its signal. When someone trades with
it, it doesn't wait for the next tick: ``on_fill`` wakes it, and it immediately
quotes again, leaning away from the position it just picked up.

``on_fill`` (like ``on_trade`` and ``on_reject``) only exists on Tier L1; on L0
this runs as a plain tick-by-tick maker. Try it:

    from tradingplayground import run_l1_match
    from reactive_maker import ReactiveMaker
    print(run_l1_match(ReactiveMaker, seed=1, metered=True))

Requoting is not free money: every wake-up costs compute time, and a quote that
was just hit is often the one that was priced wrong. With a tight half_spread
(say 35) reacting gains nothing; with a wider one it beats waiting.
"""
from tradingplayground import Strategy, Side


class ReactiveMaker(Strategy):
    def __init__(self, half_spread=70, size=5, inventory_skew=3):
        self.half_spread = half_spread
        self.size = size
        self.inventory_skew = inventory_skew

    def quote(self, obs):
        for order in obs.own_orders:
            self.cancel(order.id)
        ref = obs.signal - self.inventory_skew * obs.position
        self.limit(Side.BUY, ref - self.half_spread, self.size)
        self.limit(Side.SELL, ref + self.half_spread, self.size)

    def on_step(self, obs):
        self.quote(obs)

    def on_fill(self, obs, fills):
        self.quote(obs)
