"""An L1 event strategy: overrides on_md (not on_step). Lifts a resting ask that
is cheap vs its signal, hits a bid that is rich — a latency-sensitive taker, the
kind Tier L1 exists to model. Used by test_parity_l1.py in- and out-of-process."""
from tradingplayground import Strategy, Side


class EventTaker(Strategy):
    def on_md(self, obs):
        ba = obs.best_ask
        bb = obs.best_bid
        if ba is not None and ba < obs.signal:
            self.market(Side.BUY, 3)
        elif bb is not None and bb > obs.signal:
            self.market(Side.SELL, 3)
