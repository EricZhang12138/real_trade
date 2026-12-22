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


def _forbidden_callables():
    """C callables whose invocation during a measured step means the strategy
    is attacking the meter [D-C5]: killing/replacing the counting hooks,
    smuggling compute into unmetered threads, or introspecting its way to the
    host's meter state (frames / gc). Membership is identity. Side effect of
    the last group: code that walks frames in on_md — including stdlib paths
    like warnings.warn — forfeits; metered strategies must not introspect."""
    import gc
    f = [sys.settrace, sys.setprofile, sys._getframe,
         gc.get_objects, gc.get_referrers, gc.get_referents]
    try:
        import _thread
        f.append(_thread.start_new_thread)      # threading.Thread.start lands here
    except ImportError:
        pass
    if hasattr(sys, "monitoring"):
        mon = sys.monitoring
        f += [mon.set_events, mon.register_callback, mon.use_tool_id, mon.free_tool_id]
    return frozenset(f)


_FORBIDDEN = _forbidden_callables()


class _Meter:
    """Deterministic compute meter (Tier L1 Phase C [D-C1]): executed bytecodes
    + a surcharge per C call, so builtins are not a free lunch. Identical
    counting to the kit's OpcodeMeter (kit/src/tradingplayground/metering.py,
    duplicated because this file ships alone into the sandbox) — this host is
    the canonical league environment [D-C2]. sys.monitoring on >= 3.12 (the
    settrace opcode path under-counts first calls there and leaks code-object
    instrumentation across runs); settrace/setprofile below. Hook callbacks are
    never themselves counted.

    Tamper resistance [D-C5]: the meter is owned by the host loop, never by
    the strategy object, and its counting state lives only on this instance —
    which user code cannot reach without frame/gc introspection (forbidden).
    Calling any hook-control function trips `poisoned` (the CALL/c_call event
    fires before the forbidden function executes), and after every measured
    call the host verifies the hooks were still exactly as installed —
    disable-then-restore still shows up as a forbidden call. The `_closing`
    guard keeps the host's own teardown calls from tripping its own wire.
    Residual surface (ctypes-level attacks) is accepted in-process risk; the
    deferred backstop is a redundancy audit over sampled matches."""

    _USE_MONITORING = sys.version_info >= (3, 12)
    _tool_ready = False

    def __init__(self, ns_per_opcode=10, ns_per_c_call=50):
        self.ns_per_opcode = int(ns_per_opcode)
        self.ns_per_c_call = int(ns_per_c_call)
        self.opcodes = 0
        self.c_calls = 0
        self.poisoned = ""    # non-empty = tamper reason; sticky for the match
        self._closing = False

    @property
    def cost_ns(self):
        return self.opcodes * self.ns_per_opcode + self.c_calls * self.ns_per_c_call

    # --- legacy settrace path (< 3.12) ---
    def _trace(self, frame, event, arg):
        if event == "call":
            frame.f_trace_opcodes = True
        elif event == "opcode":
            self.opcodes += 1
        return self._trace

    def _profile(self, frame, event, arg):
        if event == "c_call" and not self._closing:
            if arg in _FORBIDDEN:
                self.poisoned = self.poisoned or "forbidden-call"
            self.c_calls += 1

    def _measure_monitoring(self, fn, args):
        mon = sys.monitoring
        events = mon.events.INSTRUCTION | mon.events.CALL
        if not _Meter._tool_ready:
            mon.use_tool_id(mon.PROFILER_ID, "tp-meter")
            _Meter._tool_ready = True

        # Per-measure closures over `self`: no counting state on any module/
        # class attribute a strategy could reach and silently rewrite.
        def on_instr(code, offset):
            if not self._closing:
                self.opcodes += 1

        def on_call(code, offset, callable_, arg0):
            if self._closing:
                return
            if callable_ in _FORBIDDEN:
                self.poisoned = self.poisoned or "forbidden-call"
            if not hasattr(callable_, "__code__"):
                self.c_calls += 1

        mon.register_callback(mon.PROFILER_ID, mon.events.INSTRUCTION, on_instr)
        mon.register_callback(mon.PROFILER_ID, mon.events.CALL, on_call)
        mon.set_events(mon.PROFILER_ID, events)
        try:
            return fn(*args)
        finally:
            self._closing = True        # our own teardown must not trip the wire
            armed = mon.get_events(mon.PROFILER_ID)
            prev_i = mon.register_callback(mon.PROFILER_ID, mon.events.INSTRUCTION, None)
            prev_c = mon.register_callback(mon.PROFILER_ID, mon.events.CALL, None)
            mon.set_events(mon.PROFILER_ID, 0)
            if armed != events or prev_i is not on_instr or prev_c is not on_call:
                self.poisoned = self.poisoned or "hooks-tampered"

    def _measure_settrace(self, fn, args):
        # Installation must not trip our own wire: once setprofile is live, the
        # sys.settrace call right after is itself a c_call it would see.
        self._closing = True
        sys.setprofile(self._profile)
        sys.settrace(self._trace)
        self._closing = False
        try:
            return fn(*args)
        finally:
            self._closing = True        # our own teardown must not trip the wire
            # == not `is`: gettrace returns the stored bound method, and bound
            # methods compare equal but are not identical.
            if sys.gettrace() != self._trace or sys.getprofile() != self._profile:
                self.poisoned = self.poisoned or "hooks-tampered"
            sys.settrace(None)
            sys.setprofile(None)

    def measure(self, fn, *args):
        self.opcodes = 0
        self.c_calls = 0
        self._closing = False
        if self._USE_MONITORING:
            return self._measure_monitoring(fn, args)
        return self._measure_settrace(fn, args)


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
        self.on_md(obs)
        return {"orders": self._orders, "cancels": self._cancels}


def _metered_step(strat, meter, obs):
    """Host-owned metering [D-C5]: the meter never lives on the strategy
    object (a forged `_meter`/`_last_cost_ns` attribute is inert) and the host
    builds the reply itself. Any tamper evidence — a forbidden call, hooks not
    as installed, or the impossible zero-opcode step — forfeits the rest of
    the match: this step and every later one replies `cheat` with no orders."""
    if not meter.poisoned:
        out = meter.measure(strat._run_step, obs)
        if not meter.poisoned and meter.opcodes == 0:
            meter.poisoned = "zero-count"   # _run_step alone executes opcodes
        if not meter.poisoned:
            return {"orders": out.get("orders", []), "cancels": out.get("cancels", []),
                    "cost_ns": meter.cost_ns}
    return {"orders": [], "cancels": [], "cost_ns": -1, "cheat": meter.poisoned}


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
    meter = None                                # host-owned [D-C5], never on strat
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
                meter = _Meter(m.get("ns_per_opcode", 10),
                               m.get("ns_per_c_call", 50))
            try:
                strat.on_start(_Config(**msg.get("config", {})))
            except Exception:
                pass
        elif kind == "step":
            try:
                obs = _Obs(msg["obs"])
                reply = _metered_step(strat, meter, obs) if meter is not None \
                    else strat._run_step(obs)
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
