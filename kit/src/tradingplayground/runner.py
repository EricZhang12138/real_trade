"""Run a strategy against the house bots, locally."""
from ._core import (run_match as _run_match, run_l1_match as _run_l1_match,
                    L1Config, default_config)

PLAYER_NAME = "you"


class Result:
    """Friendly view of a finished match (your result + full standings).

    ``rank`` counts the house bots too. The informed traders know the real price
    and usually finish on top, so judge a strategy by its ``pnl`` over many
    seeds, not by whether it ranked first."""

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


def run_match(strategy, seed=1, steps=2000, out=None, config=None, budget_ms=0.0, data_level=None):
    """Run one seeded match: house bots + your strategy.

    The house bots are a market maker, noise traders and informed traders (the
    only ones who trade on the hidden fair price).

    ``strategy`` may be a Strategy subclass or an instance. Returns a ``Result``.
    Pass ``out="match.jsonl"`` to also write the full canonical log.

    ``data_level`` is how much of the book you are shown: 1 = the best bid and
    ask, 2 = every price (the default), 3 = every order as well (GUIDE.md, 2).
    """
    strat = strategy() if isinstance(strategy, type) else strategy
    cfg = config if config is not None else default_config(seed)
    cfg.seed = seed
    if steps:
        cfg.num_steps = steps
    if data_level is not None:
        cfg.data_level = int(data_level)
    raw = _run_match(strat, cfg, out or "", float(budget_ms))
    return Result(raw)


def run_l1_match(strategy, seed=1, steps=2000, latency_ns=0, out=None,
                 config=None, l1=None, budget_ms=0.0,
                 metered=False, ns_per_opcode=10, ns_per_c_call=50, data_level=None):
    """Run one seeded Tier-L1 (virtual-time, modeled-latency) match.

    Same house bots + your strategy, but event-driven: you are woken on each
    market tick and the orders you queue reach the matcher after ``latency_ns``
    (0 = the L1Config default). A lower latency reacts sooner and wins priority.

    ``metered=True`` (Phase C) replaces the declared latency with the measured
    cost of each ``on_md`` call — bytecodes executed plus a C-call surcharge,
    converted at ``ns_per_opcode`` / ``ns_per_c_call``. Deterministic: same
    code + same CPython + same environment => same cost. Tighter code wins.
    """
    strat = strategy() if isinstance(strategy, type) else strategy
    if metered:
        from .metering import OpcodeMeter
        strat._meter = OpcodeMeter(ns_per_opcode, ns_per_c_call)
    else:
        strat._meter = None   # a reused object must not stay armed
    cfg = config if config is not None else default_config(seed)
    cfg.seed = seed
    if steps:
        cfg.num_steps = steps
    if data_level is not None:
        cfg.data_level = int(data_level)
    raw = _run_l1_match(strat, cfg, l1 if l1 is not None else L1Config(),
                        int(latency_ns), out or "", float(budget_ms))
    return Result(raw)
