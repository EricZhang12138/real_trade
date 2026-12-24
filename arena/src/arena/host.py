"""Sandboxed strategy host (the UNTRUSTED side).

Runs inside the sandbox. Shims ``tradingplayground`` with a pure-Python Strategy
API (no native engine), loads the user's strategy, then serves the NDJSON
protocol on stdin/stdout: start -> seed rng (and, if asked, say which L1 wake-up
hooks exist); step / wake -> actions; end -> exit.

The start message carries the seed of this strategy's own random stream, never
the match seed: whoever has the match seed can work out the hidden fair price.

Deploy ships only this file + rng.py into the sandbox image — never the trusted
worker/web code.
"""
import importlib.util
import json
import sys
import types

from arena.rng import Rng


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
    """A public trade. ``aggressor`` is the side that crossed: Side.BUY means a
    buyer took a resting ask. Who traded is never shown."""
    __slots__ = ("seq", "px", "qty", "aggressor")

    def __init__(self, t):
        self.seq, self.px, self.qty, self.aggressor = t


class _Fill:
    __slots__ = ("order_id", "side", "px", "qty")

    def __init__(self, f):
        self.order_id, self.side, self.px, self.qty = f


class _Reject:
    __slots__ = ("reason", "side", "px", "qty")

    def __init__(self, r):
        self.reason, self.side, self.px, self.qty = r


class _Obs:
    def __init__(self, d):
        self.step = d["step"]
        self.steps_remaining = d["steps_remaining"]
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

    # The same three, ignoring your own resting orders.
    def _others_best(self, levels, side):
        for px, qty in levels:
            mine = sum(o.qty_open for o in self.own_orders if o.side == side and o.px == px)
            if qty > mine:
                return px
        return None

    @property
    def others_bid(self):
        return self._others_best(self.bids, Side.BUY)

    @property
    def others_ask(self):
        return self._others_best(self.asks, Side.SELL)

    @property
    def others_mid(self):
        b, a = self.others_bid, self.others_ask
        return (b + a) // 2 if b is not None and a is not None else None


class _Config(types.SimpleNamespace):
    pass


def _forbidden_callables():
    """C callables whose invocation during a measured step is tamper evidence
    [D-C5]: killing/replacing the counting hooks, re-arming/clearing the
    monitoring tool, smuggling compute into unmetered threads, compiling/
    exec'ing fresh code, or introspecting toward the host's meter state
    (frames / gc). Membership is by identity; the CALL/c_call event fires
    before the forbidden callable runs. Side effect: code that walks frames in
    on_md — including stdlib paths like warnings.warn — forfeits; metered
    strategies must not introspect."""
    import gc
    f = [sys.settrace, sys.setprofile, sys._getframe,
         gc.get_objects, gc.get_referrers, gc.get_referents,
         exec, eval, compile]
    try:
        import _thread
        f.append(_thread.start_new_thread)      # threading.Thread.start lands here
    except ImportError:
        pass
    if hasattr(sys, "monitoring"):
        # Derive the WHOLE monitoring control/introspection surface from the
        # live API, not a hand list — this automatically covers clear_tool_id,
        # restart_events, set_local_events and any future entry point, closing
        # the gap where a hand-enumerated set missed the newer mutators.
        mon = sys.monitoring
        for _name in dir(mon):
            if _name.startswith("_"):
                continue
            _attr = getattr(mon, _name, None)
            if callable(_attr):
                f.append(_attr)
    return frozenset(f)


_FORBIDDEN = _forbidden_callables()
_HOST_GLOBALS = globals()    # identity gate for meter writes (see _Meter.__setattr__)


class _Meter:
    """Deterministic compute meter (Tier L1 Phase C [D-C1]): executed bytecodes
    + a surcharge per C call, so builtins are not a free lunch. Identical
    counting to the kit's OpcodeMeter (kit/src/tradingplayground/metering.py,
    duplicated because this file ships alone into the sandbox) — this host is
    the canonical league environment [D-C2]. sys.monitoring on >= 3.12 (the
    settrace opcode path under-counts first calls there and leaks code-object
    instrumentation across runs); settrace/setprofile below. Hook callbacks are
    never themselves counted.

    Tamper resistance [D-C5] — DETECTION, not unreachability. In-process reach
    cannot be prevented in CPython: a strategy can obtain this instance without
    any forbidden call, by raising an exception and walking
    ``e.__traceback__.tb_frame.f_back…`` to a host frame's ``f_locals`` (and on
    3.13+ ``f_locals`` is a write-through proxy). So the meter is a tamper-EVIDENT
    object rather than an unreachable one, with three layers:
      1. ``__slots__`` + a guarded ``__setattr__``: once sealed, only code whose
         frame globals ARE this host module's may mutate the meter. A strategy's
         write (``meter.opcodes = 2``, ``meter._closing = True``,
         ``meter.ns_per_opcode = 0``) is poisoned and dropped, not applied; with
         slots there is no ``__dict__`` to write around it.
      2. the CALL hook poisons if the meter instance is ever passed as the first
         argument of ANY call in strategy code — catching ``object.__setattr__``/
         ``getattr``/``vars``/``hasattr`` aimed at the meter (the slot-guard
         bypasses) without false-positiving honest code, which never holds it.
      3. ``_FORBIDDEN`` derived from the live API (above) plus exec/eval/compile:
         killing or re-arming the hooks trips before it takes effect, and after
         every measured call the host verifies the hooks are still as installed.
    The ``_closing`` guard keeps the host's own teardown calls from tripping its
    own wire. Residual (member-descriptor ``__set__``, ctypes, novel reflection)
    is accepted in-process risk — but note the redundancy-audit backstop cannot
    catch a DETERMINISTIC forge (it reproduces bit-identically), so detection
    here is the primary defense, not the audit."""

    _USE_MONITORING = sys.version_info >= (3, 12)
    _tool_ready = False
    __slots__ = ("ns_per_opcode", "ns_per_c_call", "opcodes", "c_calls",
                 "poisoned", "_sealed")

    def __init__(self, ns_per_opcode=10, ns_per_c_call=50):
        object.__setattr__(self, "_sealed", False)   # bootstrap before the guard
        self.ns_per_opcode = int(ns_per_opcode)
        self.ns_per_c_call = int(ns_per_c_call)
        self.opcodes = 0
        self.c_calls = 0
        self.poisoned = ""    # non-empty = tamper reason; sticky for the match
        object.__setattr__(self, "_sealed", True)

    def __setattr__(self, name, value):
        # Tamper-evident write barrier [D-C5]. Once sealed, the ONLY legitimate
        # writers are this host module's own code (the counting callbacks use
        # object.__setattr__ to bypass this path entirely; see below). A
        # strategy's `meter.opcodes = 2` runs under the user_strategy module
        # globals — a distinct dict object — so it is poisoned and dropped, not
        # applied. With __slots__ there is no __dict__ to write around it.
        if object.__getattribute__(self, "_sealed"):
            if sys._getframe(1).f_globals is not _HOST_GLOBALS:
                object.__setattr__(
                    self, "poisoned",
                    object.__getattribute__(self, "poisoned") or "meter-write")
                return
        object.__setattr__(self, name, value)

    @property
    def cost_ns(self):
        return self.opcodes * self.ns_per_opcode + self.c_calls * self.ns_per_c_call

    # Counting writes use object.__setattr__ for two reasons: they must bypass
    # the guarded __setattr__ above (which is for STRATEGY writes), and they run
    # inside the hook callbacks, which the interpreter does not re-monitor — so
    # the meter never counts its own bookkeeping. The teardown's "stop counting"
    # signal is a per-measure CLOSURE local (`closing`), never a meter attribute:
    # a `self._x = ...` while instrumentation is still armed would otherwise be
    # counted, AND passing the meter to object.__setattr__ there would self-trip
    # the meter-as-argument wire. Counting state thus lives only on this instance
    # (opcodes/c_calls) and in closure cells a strategy cannot name.

    def _measure_monitoring(self, fn, args):
        mon = sys.monitoring
        events = mon.events.INSTRUCTION | mon.events.CALL
        if not _Meter._tool_ready:
            mon.use_tool_id(mon.PROFILER_ID, "tp-meter")
            _Meter._tool_ready = True

        closing = False      # per-measure cell; flipped by the teardown below

        def on_instr(code, offset):
            if not closing:
                object.__setattr__(self, "opcodes", self.opcodes + 1)

        def on_call(code, offset, callable_, arg0):
            if closing:
                return
            if callable_ in _FORBIDDEN:
                object.__setattr__(self, "poisoned", self.poisoned or "forbidden-call")
            elif arg0 is self:
                # the meter instance must never be an argument in strategy code
                object.__setattr__(self, "poisoned", self.poisoned or "meter-touched")
            if not hasattr(callable_, "__code__"):
                object.__setattr__(self, "c_calls", self.c_calls + 1)

        mon.register_callback(mon.PROFILER_ID, mon.events.INSTRUCTION, on_instr)
        mon.register_callback(mon.PROFILER_ID, mon.events.CALL, on_call)
        mon.set_events(mon.PROFILER_ID, events)
        try:
            return fn(*args)
        finally:
            closing = True              # stop counting our own teardown
            armed = mon.get_events(mon.PROFILER_ID)
            prev_i = mon.register_callback(mon.PROFILER_ID, mon.events.INSTRUCTION, None)
            prev_c = mon.register_callback(mon.PROFILER_ID, mon.events.CALL, None)
            mon.set_events(mon.PROFILER_ID, 0)
            if armed != events or prev_i is not on_instr or prev_c is not on_call:
                object.__setattr__(self, "poisoned", self.poisoned or "hooks-tampered")

    def _measure_settrace(self, fn, args):
        closing = True       # per-measure cell; True during install + teardown
        meter = self

        def prof(frame, event, arg):
            if event == "c_call" and not closing:
                if arg in _FORBIDDEN:
                    object.__setattr__(meter, "poisoned", meter.poisoned or "forbidden-call")
                object.__setattr__(meter, "c_calls", meter.c_calls + 1)

        def tr(frame, event, arg):
            if event == "call":
                frame.f_trace_opcodes = True
            elif event == "opcode":
                object.__setattr__(meter, "opcodes", meter.opcodes + 1)
            return tr

        # Installation must not trip our own wire: once setprofile is live, the
        # sys.settrace call right after is a c_call it would see — `closing` is
        # True through install and only cleared once both hooks are armed.
        sys.setprofile(prof)
        sys.settrace(tr)
        closing = False
        try:
            return fn(*args)
        finally:
            closing = True              # stop counting our own teardown
            if sys.gettrace() is not tr or sys.getprofile() is not prof:
                object.__setattr__(meter, "poisoned", meter.poisoned or "hooks-tampered")
            sys.settrace(None)
            sys.setprofile(None)

    def measure(self, fn, *args):
        object.__setattr__(self, "opcodes", 0)
        object.__setattr__(self, "c_calls", 0)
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

    def on_trade(self, obs, trades):
        """Optional L1 wake-up: someone traded."""

    def on_fill(self, obs, fills):
        """Optional L1 wake-up: your own orders traded."""

    def on_reject(self, obs, rejects):
        """Optional L1 wake-up: your orders were refused."""

    def on_end(self, result):
        pass

    def limit(self, side, px, qty):
        self._orders.append([int(side), 0, int(px), int(qty)])

    def market(self, side, qty):
        self._orders.append([int(side), 1, 0, int(qty)])

    def cancel(self, order_id):
        self._cancels.append(int(order_id))

    def _begin(self, obs):
        self._orders = []
        self._cancels = []
        self.obs = obs
        self.position = obs.position
        self.cash = obs.cash

    def _run_step(self, obs):
        self._begin(obs)
        self.on_md(obs)
        return {"orders": self._orders, "cancels": self._cancels}

    def _run_wake(self, obs, trades, fills, rejects):
        self._begin(obs)
        if fills:
            self.on_fill(obs, fills)
        if rejects:
            self.on_reject(obs, rejects)
        if trades:
            self.on_trade(obs, trades)
        return {"orders": self._orders, "cancels": self._cancels}


def _wake_mask(strat):
    """Which L1 wake-up hooks the strategy defines (tp::WakeKind bits)."""
    return sum(bit for name, bit in (("on_trade", 1), ("on_fill", 2), ("on_reject", 4))
               if getattr(type(strat), name) is not getattr(Strategy, name))


def _describe(e):
    """Text for an exception a strategy raised, WITHOUT running any strategy
    code: its __str__ (or a property named args) could do unmetered work, or
    raise and take the host down. Built-in errors keep their message, e.g.
    "AttributeError: '_Obs' object has no attribute 'signal'"."""
    try:
        name = type.__dict__["__name__"].__get__(type(e))
        args = BaseException.args.__get__(e)
        msg = args[0] if args and type(args[0]) is str else ""
        return (f"{name}: {msg}" if msg else name)[:200]
    except Exception:
        return "error"


def _metered_call(strat, meter, fn, *args):
    """Host-owned metering [D-C5]: the meter never lives on the strategy
    object (a forged `_meter`/`_last_cost_ns` attribute is inert) and the host
    builds the reply itself. Any tamper evidence — a forbidden call, the meter
    written to or touched as a call argument from strategy code, hooks not as
    installed, or the impossible zero-opcode step — forfeits the rest of the
    match: this step and every later one replies `cheat` with no orders.

    A step that raises sends no orders but is still billed for the work it did
    before raising. Otherwise raising would be a way to think for free."""
    if not meter.poisoned:
        err = ""
        try:
            out = meter.measure(fn, *args)
        except Exception as e:
            out, err = {}, _describe(e)
        if not meter.poisoned and meter.opcodes == 0:
            meter.poisoned = "zero-count"   # the _run_* wrapper alone executes opcodes
        if not meter.poisoned:
            reply = {"orders": out.get("orders", []), "cancels": out.get("cancels", []),
                     "cost_ns": meter.cost_ns}
            if err:
                reply["error"] = err
            return reply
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
            strat.rng = Rng(msg["rng_seed"])
            if "metered" in msg:                # Phase C [D-C4]: presence = on
                m = msg["metered"] if isinstance(msg["metered"], dict) else {}
                meter = _Meter(m.get("ns_per_opcode", 10),
                               m.get("ns_per_c_call", 50))
            cfg = _Config(**msg.get("config", {}))
            strat.config = cfg                  # as the kit does: usable from on_step too
            strat.agent_id = msg.get("agent_id")
            try:
                strat.on_start(cfg)
            except Exception:
                pass
            if msg.get("wakes"):                # L1: the engine asks what to wake us for
                out.write(json.dumps({"hooks": _wake_mask(strat)}) + "\n")
                out.flush()
        elif kind in ("step", "wake"):
            try:
                if kind == "step":
                    call = (strat._run_step, _Obs(msg["obs"]))
                else:
                    call = (strat._run_wake, _Obs(msg["obs"]),
                            [_Trade(t) for t in msg["trades"]],
                            [_Fill(f) for f in msg["fills"]],
                            [_Reject(r) for r in msg["rejects"]])
                reply = _metered_call(strat, meter, *call) if meter is not None \
                    else call[0](*call[1:])
            except Exception as e:
                # A bug in the strategy skips this step, not the match. The text
                # is only for upload validation, which shows it to the author.
                reply = {"orders": [], "cancels": [], "error": _describe(e)}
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
