"""Phase C twin (wasteful): same decisions as the tight twin, after a pointless
burn of ~30k loop iterations. Under metering that is real virtual latency."""
from tradingplayground import Strategy, Side


class WastefulTaker(Strategy):
    def on_md(self, obs):
        n = 0
        for _ in range(30000):
            n += 1
        ba = obs.best_ask
        bb = obs.best_bid
        if ba is not None and ba < obs.signal:
            self.market(Side.BUY, 5)
        elif bb is not None and bb > obs.signal:
            self.market(Side.SELL, 5)
