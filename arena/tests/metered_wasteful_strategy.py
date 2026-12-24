"""Phase C twin (wasteful): same quotes as the tight twin, after a pointless
burn of ~30k loop iterations. Under metering that is real virtual latency: more
than a whole tick, so its quotes are always out of date."""
from tradingplayground import Strategy, Side


class WastefulMaker(Strategy):
    def on_start(self, config):
        self.mid = config.mu

    def on_md(self, obs):
        n = 0
        for _ in range(30000):
            n += 1
        for o in obs.own_orders:
            self.cancel(o.id)
        m = obs.others_mid
        if m is not None:
            self.mid = m
        ref = self.mid - 4 * obs.position
        self.limit(Side.BUY, ref - 25, 5)
        self.limit(Side.SELL, ref + 25, 5)
