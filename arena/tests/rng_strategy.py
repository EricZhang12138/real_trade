"""A strategy that uses self.rng — to check the ported RNG matches the engine."""
from tradingplayground import Strategy, Side


class RandomTaker(Strategy):
    def on_step(self, obs):
        if self.rng.below(100) < 30:
            side = Side.BUY if self.rng.below(2) == 0 else Side.SELL
            self.market(side, 1 + self.rng.below(3))
