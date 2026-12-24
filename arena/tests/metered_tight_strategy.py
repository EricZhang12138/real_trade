"""Phase C twin (tight): a market maker that does only the work it needs. Its
wasteful twin posts the same quotes after a pointless burn — the meter prices
the difference: the later a maker's quotes arrive, the longer its old ones sit
in the book at a stale price."""
from tradingplayground import Strategy, Side


class TightMaker(Strategy):
    def on_start(self, config):
        self.mid = config.mu

    def on_md(self, obs):
        for o in obs.own_orders:
            self.cancel(o.id)
        m = obs.others_mid
        if m is not None:
            self.mid = m
        ref = self.mid - 4 * obs.position
        self.limit(Side.BUY, ref - 25, 5)
        self.limit(Side.SELL, ref + 25, 5)
