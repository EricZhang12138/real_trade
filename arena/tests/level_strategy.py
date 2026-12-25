"""A strategy whose orders depend on everything its data level shows it of the
book, on ticks and on wake-ups, so a difference between the in-process and the
sandboxed paths shows up in its orders (docs/data-levels-design.md). Used by
test_data_levels.py."""
from tradingplayground import Strategy, Side


class LevelUser(Strategy):
    def on_start(self, config):
        self.level = config.data_level

    def shown(self, obs):
        """A number made of all it can see of the book at its level."""
        n = len(obs.bids) + 3 * len(obs.asks) + 17 * (self.level == 3)    # config.data_level reaches it too
        n += sum(px + 7 * qty for px, qty in obs.bids)
        n += sum(px + 11 * qty for px, qty in obs.asks)
        if obs.bid_orders is not None:                  # data level 3: every order
            mine = {o.id for o in obs.own_orders}
            ahead = 0
            for oid, px, qty in obs.bid_orders:         # best price first, then the queue
                if oid in mine:
                    break
                ahead += qty
            n += 13 * ahead + sum(oid + px + qty for oid, px, qty in obs.ask_orders)
            if obs.bid_orders:                          # an order is a tuple, in the kit and in the sandbox alike
                n += 23 * (tuple(obs.bid_orders[0]) == obs.bid_orders[0])
        return n

    def quote(self, obs, extra):
        if obs.best_bid is None or obs.best_ask is None:
            return
        for o in obs.own_orders:
            self.cancel(o.id)
        size = 1 + (self.shown(obs) + extra) % 4
        self.limit(Side.BUY, obs.best_bid, size)
        self.limit(Side.SELL, obs.best_ask, size)

    def on_md(self, obs):
        self.quote(obs, 0)

    def on_fill(self, obs, fills):                      # L1: woken between ticks
        self.quote(obs, sum(f.qty for f in fills))
