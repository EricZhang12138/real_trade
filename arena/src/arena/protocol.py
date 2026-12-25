"""Worker-side (trusted) serialization for the strategy protocol.

A match observation becomes a plain integer dict sent to the sandboxed strategy;
its reply is a list of integer orders/cancels. NDJSON, one message per step.

Nothing here tells a strategy what the asset is worth: no price signal, no
match seed (the seed would let it work the fair price out), and no names on
trades. It gets the book and the trades (docs/hidden-price-design.md). The
numbers it gets say nothing more: a trade's is a count of trades, an order's id
is scrambled by the engine before it comes here (docs/order-numbers-design.md).
"""
from tradingplayground import Side

# side: 0=buy 1=sell · type: 0=limit 1=market


def _trade(t):
    """[seq, px, qty, aggressor side]. Anonymous: never who traded."""
    return [t.seq, t.px, t.qty, 0 if t.aggressor == Side.BUY else 1]


def obs_to_dict(obs):
    d = {
        "step": obs.step,
        "steps_remaining": obs.steps_remaining,
        "position": obs.position,
        "cash": obs.cash,
        "bids": [[p, q] for (p, q) in obs.bids],
        "asks": [[p, q] for (p, q) in obs.asks],
        "own_orders": [[o.id, (0 if o.side == Side.BUY else 1), o.px, o.qty_open]
                       for o in obs.own_orders],
        "recent_trades": [_trade(t) for t in obs.recent_trades],
    }
    # Data level 3 only: every resting order as [id, px, qty], never whose it is.
    # Below level 3 the message is exactly what it always was, so a level 2
    # match costs a metered strategy what it did before.
    bid_orders = obs.bid_orders
    if bid_orders is not None:
        d["bid_orders"] = [list(o) for o in bid_orders]
        d["ask_orders"] = [list(o) for o in obs.ask_orders]
    return d


def wake_to_dict(wake):
    """Tier L1 wake-up: what happened since the strategy last ran."""
    side = lambda s: 0 if s == Side.BUY else 1      # noqa: E731
    return {
        "trades": [_trade(t) for t in wake.trades],
        "fills": [[f.order_id, side(f.side), f.px, f.qty] for f in wake.fills],
        "rejects": [[r.reason, side(r.side), r.px, r.qty] for r in wake.rejects],
    }


def config_to_dict(config):
    return {
        "num_steps": config.num_steps,
        "position_limit": config.position_limit,
        "mu": config.mu,                      # the opening price
        "data_level": config.data_level,      # how much of the book it is shown (1, 2 or 3)
    }
