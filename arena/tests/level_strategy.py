"""A strategy whose orders depend on everything its data level shows it of the
book: every price, size and id, the order they come in and the types they come
as, on ticks and on wake-ups. Any difference between what an in-process strategy
and a sandboxed one are shown changes its orders, and with them the match
(docs/data-levels-design.md). Used by test_data_levels.py."""
from tradingplayground import Strategy, Side


class LevelUser(Strategy):
    def on_start(self, config):
        self.level = config.data_level

    def shown(self, obs):
        """A number made of all it can see of the book at its level. Each thing
        counts by its place in line, so swapping two changes the number."""
        n = 17 * (self.level == 3)                      # config.data_level reaches it too
        for i, (px, qty) in enumerate(obs.bids):
            n += (i + 1) * (3 * px + 5 * qty)
        for i, (px, qty) in enumerate(obs.asks):
            n += (i + 2) * (7 * px + 11 * qty)
        mine = {o.id for o in obs.own_orders}
        for side, orders in ((1, obs.bid_orders), (2, obs.ask_orders)):
            if orders is None:                          # below data level 3
                continue
            n += 1009 * side * isinstance(orders, tuple)
            ahead = 0                                   # what stands before my first order on this side
            for i, o in enumerate(orders):
                oid, px, qty = o
                n += (i + 1) * side * (13 * oid + 17 * px + 19 * qty) + 23 * isinstance(o, tuple)
                if oid in mine:
                    n += 29 * side * ahead
                    mine = set()
                ahead += qty
        return n

    def quote(self, obs, extra):
        if obs.best_bid is None or obs.best_ask is None:
            return
        for o in obs.own_orders:
            self.cancel(o.id)
        # Scrambled, so that a change of any size in what it was shown changes the orders.
        h = ((self.shown(obs) + extra) * 2654435761) % 4294967296
        self.limit(Side.BUY, obs.best_bid, 1 + (h >> 13) % 4)
        self.limit(Side.SELL, obs.best_ask, 1 + (h >> 19) % 4)

    def on_md(self, obs):
        self.quote(obs, 0)

    def on_fill(self, obs, fills):                      # L1: woken between ticks by its own fills
        self.quote(obs, sum(f.qty for f in fills))

    def on_trade(self, obs, trades):                    # and by every other trade
        if len(trades) % 2:
            self.quote(obs, len(trades))
