"""Match worker (TRUSTED): runs a match with sandboxed players + house bots.

Each player is a RemoteStrategy — a kit Strategy whose on_step ships the
observation to its sandboxed process and applies the reply. House bots run
in-process (C++). The engine never executes untrusted code in its own process.
"""
import tradingplayground._core as _core
from tradingplayground import Strategy, Side

from .protocol import obs_to_dict, config_to_dict


class RemoteStrategy(Strategy):
    def __init__(self, proc):
        self.proc = proc
        self.failed = False

    def on_start(self, config):
        try:
            self.proc.send({"type": "start", "seed": int(config.seed),
                            "agent_id": int(self.agent_id),
                            "config": config_to_dict(config)})
        except Exception:
            self.failed = True

    def on_step(self, obs):
        if self.failed:
            return
        try:
            self.proc.send({"type": "step", "obs": obs_to_dict(obs)})
            reply = self.proc.recv()
        except Exception:
            self.failed = True        # timeout / crash -> forfeit remaining steps
            return
        for side, typ, px, qty in reply.get("orders", []):
            s = Side.BUY if side == 0 else Side.SELL
            if typ == 0:
                self.limit(s, px, qty)
            else:
                self.market(s, qty)
        for cid in reply.get("cancels", []):
            self.cancel(cid)

    def on_end(self, result):
        try:
            self.proc.send({"type": "end"})
        except Exception:
            pass


def run_one_match(players, config, sandbox, out_path="", budget_ms=0.0):
    """players: list of (name, strategy_path). Returns the MatchResult."""
    procs, strategies, names = [], [], []
    for name, path in players:
        proc = sandbox.spawn(path)
        procs.append(proc)
        strategies.append(RemoteStrategy(proc))
        names.append(name)
    try:
        return _core.run_match_players(strategies, names, config, out_path, float(budget_ms))
    finally:
        for proc in procs:
            proc.close()


def run_one_l1_match(players, config, sandbox, latencies=None, l1=None,
                     out_path="", budget_ms=0.0):
    """Tier-L1 variant of run_one_match. ``latencies`` is a per-player declared
    compute latency (ns), aligned with ``players`` (0 / omitted = L1Config default).
    The sandbox transport is identical to L0 — a tick wake is just a step."""
    procs, strategies, names = [], [], []
    for name, path in players:
        proc = sandbox.spawn(path)
        procs.append(proc)
        strategies.append(RemoteStrategy(proc))
        names.append(name)
    lats = list(latencies) if latencies is not None else [0] * len(players)
    try:
        return _core.run_l1_match_players(strategies, names, lats, config,
                                          l1 if l1 is not None else _core.L1Config(),
                                          out_path, float(budget_ms))
    finally:
        for proc in procs:
            proc.close()
