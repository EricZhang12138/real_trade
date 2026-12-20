"""Example strategy: a simple market maker.

You post a two-sided quote around your signal (a noisy estimate of the hidden
fair value) and earn the spread when others trade with you. You lean the quote
against your inventory so you drift back toward flat and stay inside the
position limit.

Why make instead of take? A taker pays the spread on every trade; a maker earns
it. This simple maker already beats the house bots most of the time.

Ideas to improve it: tune ``half_spread`` / ``inventory_skew``, scale ``size``
with your confidence, widen quotes when your inventory is large, or pull a side
entirely when you're near the position limit.
"""
from tradingplayground import Strategy, Side


class MarketMaker(Strategy):
    def __init__(self, half_spread=35, size=5, inventory_skew=3):
        self.half_spread = half_spread
        self.size = size
        self.inventory_skew = inventory_skew

    def on_step(self, obs):
        # Refresh: drop last step's quotes before re-posting.
        for order in obs.own_orders:
            self.cancel(order.id)

        # Center quotes on your signal, shifted against your inventory.
        ref = obs.signal - self.inventory_skew * obs.position
        self.limit(Side.BUY,  ref - self.half_spread, self.size)
        self.limit(Side.SELL, ref + self.half_spread, self.size)
