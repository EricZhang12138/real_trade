"""Worker-side (trusted) serialization for the strategy protocol.

A match observation becomes a plain integer dict sent to the sandboxed strategy;
its reply is a list of integer orders/cancels. NDJSON, one message per step.
"""
from tradingplayground import Side

# side: 0=buy 1=sell · type: 0=limit 1=market


def obs_to_dict(obs):
    return {
        "step": obs.step,
        "steps_remaining": obs.steps_remaining,
        "signal": obs.signal,
        "position": obs.position,
        "cash": obs.cash,
        "bids": [[p, q] for (p, q) in obs.bids],
        "asks": [[p, q] for (p, q) in obs.asks],
        "own_orders": [[o.id, (0 if o.side == Side.BUY else 1), o.px, o.qty_open]
                       for o in obs.own_orders],
        "recent_trades": [[t.px, t.qty] for t in obs.recent_trades],
    }


def wake_to_dict(wake):
    """Tier L1 wake-up: what happened since the strategy last ran."""
    side = lambda s: 0 if s == Side.BUY else 1      # noqa: E731
    return {
        "trades": [[t.px, t.qty] for t in wake.trades],
        "fills": [[f.order_id, side(f.side), f.px, f.qty] for f in wake.fills],
        "rejects": [[r.reason, side(r.side), r.px, r.qty] for r in wake.rejects],
    }


def config_to_dict(config):
    return {
        "num_steps": config.num_steps,
        "position_limit": config.position_limit,
        "signal_sigma": config.signal_sigma,
        "mu": config.mu,
    }
