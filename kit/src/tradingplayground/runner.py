"""Run a strategy against the house bots, locally."""
from ._core import run_match as _run_match, default_config

PLAYER_NAME = "you"


class Result:
    """Friendly view of a finished match (your result + full standings)."""

    def __init__(self, raw):
        self.raw = raw
        self.final_fair = raw.final_fair
        self.volume = raw.total_volume
        self.log_hash = raw.log_hash
        self.standings = list(raw.outcomes)          # sorted by rank
        me = next(o for o in raw.outcomes if o.name == PLAYER_NAME)
        self.pnl = me.pnl
        self.rank = me.rank
        self.position = me.position
        self.field = len(self.standings)

    def __repr__(self):
        return (f"Result(pnl={self.pnl}, rank={self.rank}/{self.field}, "
                f"position={self.position}, volume={self.volume})")


def run_match(strategy, seed=1, steps=2000, out=None, config=None, budget_ms=0.0):
    """Run one seeded match: house bots + your strategy.

    ``strategy`` may be a Strategy subclass or an instance. Returns a ``Result``.
    Pass ``out="match.jsonl"`` to also write the full canonical log.
    """
    strat = strategy() if isinstance(strategy, type) else strategy
    cfg = config if config is not None else default_config(seed)
    cfg.seed = seed
    if steps:
        cfg.num_steps = steps
    raw = _run_match(strat, cfg, out or "", float(budget_ms))
    return Result(raw)
