"""An L1 event strategy: overrides on_md (not on_step). It follows the tape:
when buyers have been crossing since it last looked it buys, when sellers have
it sells. It reads every field of a public trade (seq, qty, aggressor), so a
difference between the in-process and sandboxed paths shows up in its orders.
Used by test_parity_l1.py in- and out-of-process, and by test_metered_l1.py."""
from tradingplayground import Strategy, Side


class EventTaker(Strategy):
    def on_start(self, config):
        self.seen = 0

    def on_md(self, obs):
        flow = 0
        for t in obs.recent_trades:
            if t.seq > self.seen:
                self.seen = t.seq
                flow += t.qty if t.aggressor == Side.BUY else -t.qty
        if flow >= 4 and obs.position < 30 and obs.best_ask is not None:
            self.market(Side.BUY, 3)
        elif flow <= -4 and obs.position > -30 and obs.best_bid is not None:
            self.market(Side.SELL, 3)
