"""Example L1 strategy: a market maker that reacts to its own fills.

On every tick it quotes both sides around the middle of everyone else's quotes.
When someone trades with it, it doesn't wait for the next tick: ``on_fill`` wakes
it, and it immediately quotes again, leaning away from the position it just
picked up.

``on_fill`` (like ``on_trade`` and ``on_reject``) only exists on Tier L1; on L0
this runs as a plain tick-by-tick maker. Try it:

    from tradingplayground import run_l1_match
    from reactive_maker import ReactiveMaker
    print(run_l1_match(ReactiveMaker, seed=1, metered=True))

Requoting is not free money: every wake-up costs compute time, and a quote that
was just hit is often the one that was priced wrong. Against an identical maker
that only acts on ticks, reacting wins at this half_spread; at 35 or wider it
gains nothing, because such quotes are rarely the ones being hit.
"""
from tradingplayground import Strategy, Side


class ReactiveMaker(Strategy):
    def __init__(self, half_spread=25, size=5, inventory_skew=4):
        self.half_spread = half_spread
        self.size = size
        self.inventory_skew = inventory_skew

    def on_start(self, config):
        self.mid = config.mu

    def quote(self, obs):
        for order in obs.own_orders:
            self.cancel(order.id)
        if obs.others_mid is not None:
            self.mid = obs.others_mid
        ref = self.mid - self.inventory_skew * obs.position
        self.limit(Side.BUY, ref - self.half_spread, self.size)
        self.limit(Side.SELL, ref + self.half_spread, self.size)

    def on_step(self, obs):
        self.quote(obs)

    def on_fill(self, obs, fills):
        self.quote(obs)
