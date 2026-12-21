"""Phase C twin (tight): minimal-work signal taker. Its wasteful twin does the
same trades after a pointless burn — the meter prices the difference."""
from tradingplayground import Strategy, Side


class TightTaker(Strategy):
    def on_md(self, obs):
        ba = obs.best_ask
        bb = obs.best_bid
        if ba is not None and ba < obs.signal:
            self.market(Side.BUY, 5)
        elif bb is not None and bb > obs.signal:
            self.market(Side.SELL, 5)
