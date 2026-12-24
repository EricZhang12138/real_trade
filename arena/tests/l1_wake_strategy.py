"""An L1 strategy that defines all three wake-up hooks, and uses every field they
carry so a difference between the in-process and sandboxed paths shows up in its
orders. Used by test_l1_wakeups.py and test_parity_l1.py."""
from tradingplayground import Strategy, Side


class WakeMaker(Strategy):
    def on_start(self, config):
        self.lean = 0
        self.mid = config.mu
        self.seen = 0

    def _quote(self, obs, size=5):
        for o in obs.own_orders:
            self.cancel(o.id)
        if obs.others_mid is not None:
            self.mid = obs.others_mid
        ref = self.mid + self.lean - 4 * obs.position
        self.limit(Side.BUY, ref - 25, size)
        self.limit(Side.SELL, ref + 25, size)

    def on_md(self, obs):
        self.lean = self.rng.below(5) - 2
        self._quote(obs)
        if obs.step % 10 == 0:
            self.limit(Side.BUY, 9000, 101)          # over the position limit: always refused

    def on_fill(self, obs, fills):
        for f in fills:
            self.lean += (-1 if f.side == Side.BUY else 1) * f.qty + f.order_id % 2
            self.lean += 1 if f.px > self.mid else 0
        self._quote(obs)

    def on_trade(self, obs, trades):
        new = [t for t in trades if t.seq > self.seen]
        self.seen = max([self.seen] + [t.seq for t in trades])
        bought = sum(t.qty for t in new if t.aggressor == Side.BUY)
        if bought >= 4 and trades[-1].px > self.mid:
            self.lean += 3
            self._quote(obs, 4)

    def on_reject(self, obs, rejects):
        for r in rejects:
            if r.reason == 1 and r.side == Side.BUY:
                self.limit(Side.BUY, r.px + 1, r.qty - 100)
