"""Match worker (TRUSTED): runs a match with sandboxed players + house bots.

Each player is a RemoteStrategy — a kit Strategy whose on_step ships the
observation to its sandboxed process and applies the reply. House bots run
in-process (C++). The engine never executes untrusted code in its own process.
"""
import tradingplayground._core as _core
from tradingplayground import Strategy, Side

from .protocol import obs_to_dict, config_to_dict, wake_to_dict


class RemoteStrategy(Strategy):
    def __init__(self, proc, metered=None, wakes=False):
        self.proc = proc
        self.wakes = wakes              # Tier L1: ask the host which wake-up hooks exist
        self.hooks = 0                  # its answer (tp::WakeKind bits)
        self.failed = False
        self.metered = metered          # Phase C [D-C4]: None, True, or knob dict
        self._last_cost_ns = -1         # read by PyStrategyAgent after each act
        self.cheat = ""                 # D-C5: host meter tripwire reason, if any
        self.errors = 0                 # callbacks that raised (each one was skipped)
        self.first_error = ""           # what the first of them said

    def on_start(self, config):
        try:
            # The sandbox gets the seed of its own random stream, not the match
            # seed: with the match seed a strategy could work out the fair price.
            msg = {"type": "start",
                   "rng_seed": _core.agent_rng_seed(int(config.seed), int(self.agent_id)),
                   "agent_id": int(self.agent_id),
                   "config": config_to_dict(config)}
            if self.metered or isinstance(self.metered, dict):   # {} is "metered, at the default prices"
                msg["metered"] = self.metered if isinstance(self.metered, dict) else {}
            if self.wakes:
                msg["wakes"] = True
            self.proc.send(msg)
            if self.wakes:
                h = self.proc.recv().get("hooks", 0)
                self.hooks = h & 7 if isinstance(h, int) else 0
        except Exception:
            self.failed = True

    def _wake_mask(self):
        return self.hooks

    def on_step(self, obs):
        self._exchange({"type": "step", "obs": obs_to_dict(obs)})

    def _on_wake(self, obs, wake):
        self._exchange({"type": "wake", "obs": obs_to_dict(obs), **wake_to_dict(wake)})

    def _exchange(self, msg):
        self._last_cost_ns = -1         # forfeit/crash falls back to declared
        if self.failed:
            return
        try:
            self.proc.send(msg)
            reply = self.proc.recv()
        except Exception:
            self.failed = True        # timeout / crash -> forfeit remaining steps
            return
        if reply.get("cheat"):
            # The host's meter tripwired on tampering [D-C5] — the strategy
            # forfeits the rest of the match.
            self.cheat = str(reply["cheat"])
            self.failed = True
            return
        if reply.get("error"):
            # The strategy raised: that callback is skipped, the match goes on.
            # Kept so the match page can tell the author why nothing happened.
            self.errors += 1
            # The text comes from the sandbox: keep it short and plain before it
            # is stored and shown.
            self.first_error = self.first_error or \
                str(reply["error"])[:200].encode("ascii", "replace").decode("ascii")
        # Tolerate a corrupt/hostile reply: anything but a sane int means
        # "unmetered" (-1) rather than an exception that drops the step.
        c = reply.get("cost_ns", -1)
        self._last_cost_ns = c if isinstance(c, int) and 0 <= c < 2**62 else -1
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


def _fill_report(report, names, strategies):
    """Expose each player's forfeit/cheat verdict (host meter tripwire, timeout,
    or crash) and how many of its callbacks raised to the caller — the C++
    MatchResult carries outcomes but not these, so without this they are
    silently discarded."""
    if report is not None:
        report[:] = [{"name": n, "cheat": s.cheat, "failed": s.failed,
                      "errors": s.errors, "error": s.first_error}
                     for n, s in zip(names, strategies)]


def run_one_match(players, config, sandbox, out_path="", budget_ms=0.0, report=None):
    """players: list of (name, strategy_path). Returns the MatchResult.

    ``report`` (optional list): filled with per-player {name, cheat, failed}
    after the match, aligned with ``players``."""
    procs, strategies, names = [], [], []
    try:
        for name, path in players:
            proc = sandbox.spawn(path)
            procs.append(proc)
            strategies.append(RemoteStrategy(proc))
            names.append(name)
        return _core.run_match_players(strategies, names, config, out_path, float(budget_ms))
    finally:
        _fill_report(report, names, strategies)
        for proc in procs:
            proc.close()


def run_one_l1_match(players, config, sandbox, latencies=None, l1=None,
                     out_path="", budget_ms=0.0, metered=None, report=None):
    """Tier-L1 variant of run_one_match. ``latencies`` is a per-player declared
    compute latency (ns), aligned with ``players`` (0 / omitted = L1Config default).
    The sandbox transport is L0's — a tick is just a step — plus a ``wake`` message
    for strategies that define on_trade / on_fill / on_reject.

    ``metered`` (Phase C): truthy enables in-sandbox compute metering — each
    step reply carries a deterministic ``cost_ns`` that replaces the declared
    latency for that event. Pass a dict to set ``ns_per_opcode``/``ns_per_c_call``.
    """
    procs, strategies, names = [], [], []
    lats = list(latencies) if latencies is not None else [0] * len(players)
    try:
        for name, path in players:
            proc = sandbox.spawn(path)
            procs.append(proc)
            strategies.append(RemoteStrategy(proc, metered=metered, wakes=True))
            names.append(name)
        return _core.run_l1_match_players(strategies, names, lats, config,
                                          l1 if l1 is not None else _core.L1Config(),
                                          out_path, float(budget_ms))
    finally:
        _fill_report(report, names, strategies)
        for proc in procs:
            proc.close()
