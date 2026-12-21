"""Sandboxed strategy host (the UNTRUSTED side).

Runs inside the sandbox. Shims ``tradingplayground`` with a pure-Python Strategy
API (no native engine), loads the user's strategy, then serves the NDJSON
protocol on stdin/stdout: start -> seed rng; step -> actions; end -> exit.

Deploy ships only this file + rng.py into the sandbox image — never the trusted
worker/web code.
"""
import importlib.util
import json
import sys
import types

from arena.rng import make_stream


class Side:
    BUY = 0
    SELL = 1


class OrderType:
    LIMIT = 0
    MARKET = 1


class _OpenOrder:
    __slots__ = ("id", "side", "px", "qty_open")

    def __init__(self, a):
        self.id, self.side, self.px, self.qty_open = a


class _Trade:
    __slots__ = ("px", "qty")

    def __init__(self, t):
        self.px, self.qty = t


class _Obs:
    def __init__(self, d):
        self.step = d["step"]
        self.steps_remaining = d["steps_remaining"]
        self.signal = d["signal"]
        self.position = d["position"]
        self.cash = d["cash"]
        self.bids = [tuple(x) for x in d["bids"]]
        self.asks = [tuple(x) for x in d["asks"]]
        self.own_orders = [_OpenOrder(o) for o in d["own_orders"]]
        self.recent_trades = [_Trade(t) for t in d["recent_trades"]]

    @property
    def best_bid(self):
        return self.bids[0][0] if self.bids else None

    @property
    def best_ask(self):
        return self.asks[0][0] if self.asks else None

    @property
    def mid(self):
        if self.bids and self.asks:
            return (self.bids[0][0] + self.asks[0][0]) // 2
        return None


class _Config(types.SimpleNamespace):
    pass


class _Meter:
    """Deterministic compute meter (Tier L1 Phase C [D-C1]): executed bytecodes
    + a surcharge per C call, so builtins are not a free lunch. Identical
    algorithm to the kit's OpcodeMeter (kit/src/tradingplayground/metering.py,
    duplicated because this file ships alone into the sandbox) — this host is
    the canonical league environment [D-C2]. sys.monitoring on >= 3.12 (the
    settrace opcode path under-counts first calls there and leaks code-object
    instrumentation across runs); settrace/setprofile below. Hook callbacks are
    never themselves counted."""

    _USE_MONITORING = sys.version_info >= (3, 12)
    _registered = False
    _active = None

    def __init__(self, ns_per_opcode=10, ns_per_c_call=50):
        self.ns_per_opcode = int(ns_per_opcode)
        self.ns_per_c_call = int(ns_per_c_call)
        self.opcodes = 0
        self.c_calls = 0

    @property
    def cost_ns(self):
        return self.opcodes * self.ns_per_opcode + self.c_calls * self.ns_per_c_call

    # --- sys.monitoring path (>= 3.12) ---
    @classmethod
    def _on_instr(cls, code, offset):
        m = cls._active
        if m is not None:
            m.opcodes += 1

    @classmethod
    def _on_call(cls, code, offset, callable_, arg0):
        m = cls._active
        if m is not None and not hasattr(callable_, "__code__"):
            m.c_calls += 1

    @classmethod
    def _ensure_registered(cls):
        if not cls._registered:
            mon = sys.monitoring
            mon.use_tool_id(mon.PROFILER_ID, "tp-meter")
            mon.register_callback(mon.PROFILER_ID, mon.events.INSTRUCTION, cls._on_instr)
            mon.register_callback(mon.PROFILER_ID, mon.events.CALL, cls._on_call)
            cls._registered = True

    # --- legacy settrace path (< 3.12) ---
    def _trace(self, frame, event, arg):
        if event == "call":
            frame.f_trace_opcodes = True
        elif event == "opcode":
            self.opcodes += 1
        return self._trace

    def _profile(self, frame, event, arg):
        if event == "c_call":
            self.c_calls += 1

    def measure(self, fn, *args):
        self.opcodes = 0
        self.c_calls = 0
        if self._USE_MONITORING:
            mon = sys.monitoring
            type(self)._ensure_registered()
            type(self)._active = self
            mon.set_events(mon.PROFILER_ID,
                           mon.events.INSTRUCTION | mon.events.CALL)
            try:
                return fn(*args)
            finally:
                mon.set_events(mon.PROFILER_ID, 0)
                type(self)._active = None
        sys.setprofile(self._profile)
        sys.settrace(self._trace)
        try:
            return fn(*args)
        finally:
            sys.settrace(None)
            sys.setprofile(None)


class Strategy:
    """Pure-Python mirror of the kit Strategy — same API, no native engine."""

    def on_start(self, config):
        pass

    def on_step(self, obs):
        raise NotImplementedError("implement on_step(self, obs)")

    def on_md(self, obs):
        """Market-data event (Tier L1); defaults to on_step so an L0 strategy
        runs on L1 unchanged."""
        self.on_step(obs)

    def on_end(self, result):
        pass

    def limit(self, side, px, qty):
        self._orders.append([int(side), 0, int(px), int(qty)])

    def market(self, side, qty):
        self._orders.append([int(side), 1, 0, int(qty)])

    def cancel(self, order_id):
        self._cancels.append(int(order_id))

    def _run_step(self, obs):
        self._orders = []
        self._cancels = []
        self.obs = obs
        self.position = obs.position
        self.cash = obs.cash
        meter = getattr(self, "_meter", None)   # Phase C: set on "start"
        if meter is not None:
            meter.measure(self.on_md, obs)
            reply = {"orders": self._orders, "cancels": self._cancels,
                     "cost_ns": meter.cost_ns}
            return reply
        self.on_md(obs)
        return {"orders": self._orders, "cancels": self._cancels}


def _install_shim():
    mod = types.ModuleType("tradingplayground")
    mod.Strategy = Strategy
    mod.Side = Side
    mod.OrderType = OrderType
    sys.modules["tradingplayground"] = mod


def _load_strategy(path):
    spec = importlib.util.spec_from_file_location("user_strategy", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    if hasattr(mod, "STRATEGY"):
        return mod.STRATEGY
    for v in vars(mod).values():
        if isinstance(v, type) and issubclass(v, Strategy) and v is not Strategy:
            cls = v
    return cls


def main():
    _install_shim()
    strat = _load_strategy(sys.argv[1])()
    out = sys.stdout
    while True:
        line = sys.stdin.readline()
        if not line:
            break
        msg = json.loads(line)
        kind = msg["type"]
        if kind == "start":
            strat.rng = make_stream(msg["seed"], "agent", msg["agent_id"])
            if "metered" in msg:                # Phase C [D-C4]: presence = on
                m = msg["metered"] if isinstance(msg["metered"], dict) else {}
                strat._meter = _Meter(m.get("ns_per_opcode", 10),
                                      m.get("ns_per_c_call", 50))
            try:
                strat.on_start(_Config(**msg.get("config", {})))
            except Exception:
                pass
        elif kind == "step":
            try:
                reply = strat._run_step(_Obs(msg["obs"]))
            except Exception:
                reply = {"orders": [], "cancels": []}
            out.write(json.dumps(reply) + "\n")
            out.flush()
        elif kind == "end":
            try:
                strat.on_end(msg.get("result"))
            except Exception:
                pass
            break


if __name__ == "__main__":
    main()
