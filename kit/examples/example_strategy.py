"""Example strategy: a simple market maker.

Nobody tells you what the asset is worth. All you can see is the order book and
the trades. This strategy takes the middle of everyone else's quotes as the
market's current guess, posts a buy below it and a sell above it, and earns the
difference when others trade with it. It leans its quotes against its own
inventory, so it drifts back toward flat and stays inside the position limit.

Why make instead of take? A taker pays the spread on every trade; a maker earns
it. The catch: some of the house traders know the real price. When your quote is
on the wrong side of it, they are the ones who trade with you. Quote too tight
and they take your money; quote too wide and nobody trades with you. Try
``half_spread=10`` to see the first, ``half_spread=60`` to see the second.

Ideas to improve it: tune ``half_spread`` / ``inventory_skew``, pull one side
when you are near the position limit, or watch ``obs.recent_trades`` (each has
``.aggressor``: was it a buyer or a seller who crossed?) and decide whether the
book has already moved enough.
"""
from tradingplayground import Strategy, Side


class MarketMaker(Strategy):
    def __init__(self, half_spread=25, size=5, inventory_skew=4):
        self.half_spread = half_spread
        self.size = size
        self.inventory_skew = inventory_skew

    def on_start(self, config):
        self.mid = config.mu            # the opening price, until the book says otherwise

    def on_step(self, obs):
        # Refresh: drop last step's quotes before re-posting.
        for order in obs.own_orders:
            self.cancel(order.id)

        # The middle of everyone else's quotes. (obs.mid would include your own
        # quotes, and you would end up chasing yourself.)
        if obs.others_mid is not None:
            self.mid = obs.others_mid

        # Center your quotes on it, shifted against your inventory.
        ref = self.mid - self.inventory_skew * obs.position
        self.limit(Side.BUY,  ref - self.half_spread, self.size)
        self.limit(Side.SELL, ref + self.half_spread, self.size)
