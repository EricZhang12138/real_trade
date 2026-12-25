"""Sandboxed strategy host (the UNTRUSTED side).

Runs inside the sandbox. Shims ``tradingplayground`` with a pure-Python Strategy
API (no native engine), loads the user's strategy, then serves the NDJSON
protocol: start -> seed rng (and, if asked, say which L1 wake-up hooks exist);
step / wake -> actions; end -> exit.

The start message carries the seed of this strategy's own random stream, never
the match seed: whoever has the match seed can work out the hidden fair price.

Three rules keep a strategy from misreporting the work it does
(docs/sandbox-metering-design.md):

  1. The protocol runs on private copies of the two pipes. The strategy's own
     stdout goes wherever stderr goes, so print() cannot write a reply.
  2. Strategy code runs only inside _kernel: one host function that makes the
     call, copies the answer out as plain data, and lets go of everything the
     strategy made, before it returns. When metering is on, that whole
     function is what is measured. Nothing of the strategy's is looked up,
     called, compared or destroyed outside it.
  3. Automatic garbage collection is off, so a finalizer cannot run between
     callbacks. _kernel collects now and then, on the strategy's bill.

Deploy ships only this file + rng.py into the sandbox image — never the trusted
worker/web code.
"""
import enum
import gc
import json
import marshal
import os
import sys
import types

from arena.rng import Rng


class Side(enum.IntEnum):
    BUY = 0
    SELL = 1


class OrderType(enum.IntEnum):
    LIMIT = 0
    MARKET = 1


_SIDES = (Side.BUY, Side.SELL)      # wire number -> Side, as the kit gives a strategy


class _OpenOrder:
    __slots__ = ("id", "side", "px", "qty_open")

    def __init__(self, a):
        self.id, side, self.px, self.qty_open = a
        self.side = _SIDES[side]


class _Trade:
    """A public trade. ``aggressor`` is the side that crossed: Side.BUY means a
    buyer took a resting ask. Who traded is never shown."""
    __slots__ = ("seq", "px", "qty", "aggressor")

    def __init__(self, t):
        self.seq, self.px, self.qty, side = t
        self.aggressor = _SIDES[side]


class _Fill:
    __slots__ = ("order_id", "side", "px", "qty")

    def __init__(self, f):
        self.order_id, side, self.px, self.qty = f
        self.side = _SIDES[side]


class _Reject:
    __slots__ = ("reason", "side", "px", "qty")

    def __init__(self, r):
        self.reason, side, self.px, self.qty = r
        self.side = _SIDES[side]


class _Obs:
    # Every resting order as (id, px, qty), best price first and then first in
    # the queue first: data level 3 only (_ObsOrders). None below it, as in the
    # kit, so code written for level 3 fails loudly at another level. Class
    # attributes on purpose: building an observation below level 3 runs the
    # code it always ran, and a metered strategy is billed for that code
    # (test_data_levels.py pins it).
    bid_orders = None
    ask_orders = None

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


class _ObsOrders(_Obs):
    """The observation at data level 3 (docs/data-levels-design.md). A class of
    its own so that below level 3 the code that builds an observation, which a
    metered strategy is billed for, is exactly what it was."""

    def __init__(self, d):
        _Obs.__init__(self, d)
        # Tuples of tuples, as the kit gives: nothing to sort or change in place.
        self.bid_orders = tuple([tuple(x) for x in d["bid_orders"]])
        self.ask_orders = tuple([tuple(x) for x in d["ask_orders"]])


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
    f = [sys.settrace, sys.setprofile, sys._getframe,
         gc.get_objects, gc.get_referrers, gc.get_referents,
         gc.enable, gc.set_threshold,        # automatic collection must stay off (see _kernel)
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
_BUILTIN, _FUNCTION, _METHOD = types.BuiltinFunctionType, types.FunctionType, types.MethodType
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
            # Nothing is counted while this runs, so it must not run strategy
            # code. Asking the thing being called for its hash (`in` a set) or
            # for an attribute (hasattr) does exactly that when it is an object
            # with its own __hash__ or __getattr__. So: its exact type first,
            # then only questions a built-in answers by itself.
            if closing:
                return
            kind = type(callable_)
            if kind is _BUILTIN and callable_ in _FORBIDDEN:
                object.__setattr__(self, "poisoned", self.poisoned or "forbidden-call")
            elif arg0 is self:
                # the meter instance must never be an argument in strategy code
                object.__setattr__(self, "poisoned", self.poisoned or "meter-touched")
            # A Python function's instructions are counted as they run; anything
            # else that is called pays the surcharge for a C call.
            if not (kind is _FUNCTION or (kind is _METHOD and type(callable_.__func__) is _FUNCTION)):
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
        if type(name) is not str:               # a class name may be a str subclass, with its own methods
            name = "error"
        args = BaseException.args.__get__(e)
        msg = args[0] if type(args) is tuple and args and type(args[0]) is str else ""
        return (name + ": " + msg if msg else name)[:200]
    except Exception:
        return "error"


_MAX_ITEMS = 1024           # orders, or cancels, taken from one callback
_INT_LIMIT = 1 << 62        # anything larger is not a price, a size or an order id
_COLLECT_EVERY = 64         # callbacks between garbage collections (see _kernel)


def _clean(data):
    """The orders and cancels in a callback's answer, checked.

    `data` is the copy _kernel made (marshal bytes), so `out` here is built only
    of exact built-in types and reading it runs no strategy code. Anything that
    is not an order [side, type, px, qty] or an order id is dropped."""
    orders, cancels = [], []
    out = marshal.loads(data) if data else None
    if type(out) is dict:
        o, c = out.get("orders"), out.get("cancels")
        if type(o) is list:
            for x in o[:_MAX_ITEMS]:
                if (type(x) is list and len(x) == 4
                        and type(x[0]) is int and type(x[1]) is int
                        and type(x[2]) is int and type(x[3]) is int
                        and 0 <= x[0] <= 1 and 0 <= x[1] <= 1
                        and -_INT_LIMIT < x[2] < _INT_LIMIT and -_INT_LIMIT < x[3] < _INT_LIMIT):
                    orders.append([x[0], x[1], x[2], x[3]])
        if type(c) is list:
            for x in c[:_MAX_ITEMS]:
                if type(x) is int and -_INT_LIMIT < x < _INT_LIMIT:
                    cancels.append(x)
    return orders, cancels


def _step_args(msg):
    return (_Obs(msg["obs"]),)


def _wake_args(msg):
    return (_Obs(msg["obs"]),
            [_Trade(t) for t in msg["trades"]],
            [_Fill(f) for f in msg["fills"]],
            [_Reject(r) for r in msg["rejects"]])


def _step_args3(msg):                           # the same two, at data level 3
    return (_ObsOrders(msg["obs"]),)


def _wake_args3(msg):
    return (_ObsOrders(msg["obs"]),
            [_Trade(t) for t in msg["trades"]],
            [_Fill(f) for f in msg["fills"]],
            [_Reject(r) for r in msg["rejects"]])


def _kernel(strat, box, collect, _describe=_describe, _copy=marshal.dumps, _collect=gc.collect):
    """One callback from start to finish. The ONLY place strategy code runs once
    a match has started, and with metering on, the thing that is measured.

    `box` holds this callback's function, the message it is about, and the
    function that turns the message into arguments (the observation and so on).
    The arguments are built here, not by the caller: a strategy can reach the
    classes they are made of (`type(obs)`) and hang its own code on them
    (`type(obs).step = property(...)`), and that code runs when the next
    observation is built. So building one is strategy code, like the rest.

    Everything the strategy was given, returned or raised also dies here: what
    leaves is a byte copy of the answer and a string. Looking at or destroying
    an object can run strategy code (.get, __del__), and code that runs after
    the meter has stopped is free.

    marshal makes the copy: it takes only exact built-in types (a dict subclass
    or an object posing as a number is refused), in one C call."""
    fn, make, msg = box.pop()
    args, err = None, ""
    try:
        args = make(msg)
        out = fn(strat, *args)
    except Exception as e:
        out, err = None, _describe(e)
    del args
    try:
        data = _copy(out)
    except Exception:           # not plain data: there is no answer
        data = None
    del out
    if collect:
        _collect()              # cycles with finalizers: collected here, where it is paid for
    return data, err


def _metered(meter, strat, box, collect):
    """Host-owned metering [D-C5]: the meter never lives on the strategy
    object (a forged `_meter`/`_last_cost_ns` attribute is inert). Any tamper
    evidence — a forbidden call, the meter written to or touched as a call
    argument from strategy code, hooks not as installed, automatic garbage
    collection switched back on, or the impossible zero-opcode step — forfeits
    the rest of the match: this callback and every later one answers `cheat`
    with no orders.

    Returns (answer bytes, error text, cost in ns, cheat reason). A callback
    that raises sends no orders but is still billed for the work it did first."""
    if not meter.poisoned and gc.isenabled():
        meter.poisoned = "gc-enabled"
    if not meter.poisoned:
        data, err = meter.measure(_kernel, strat, box, collect)
        if not meter.poisoned and meter.opcodes == 0:
            meter.poisoned = "zero-count"   # _kernel alone executes opcodes
        if not meter.poisoned:
            return data, err, meter.cost_ns, ""
    box.clear()
    return None, "", -1, meter.poisoned


def _plain(text):
    """Text that needs no escaping inside a JSON string."""
    return "".join(ch if " " <= ch <= "~" and ch not in '"\\' else "?" for ch in text[:200])


def _reply(orders, cancels, cost=None, err="", cheat=""):
    """One reply line. Written out by hand from numbers and plain text, so it
    does not depend on anything a strategy could have changed (json, for one)."""
    parts = ['"orders":[' + ",".join("[%d,%d,%d,%d]" % (a, b, c, d) for a, b, c, d in orders) + "]",
             '"cancels":[' + ",".join("%d" % c for c in cancels) + "]"]
    if cost is not None:
        parts.append('"cost_ns":%d' % cost)
    if err:
        parts.append('"error":"%s"' % _plain(err))
    if cheat:
        parts.append('"cheat":"%s"' % _plain(cheat))
    return "{" + ",".join(parts) + "}\n"


def _install_shim():
    mod = types.ModuleType("tradingplayground")
    mod.Strategy = Strategy
    mod.Side = Side
    mod.OrderType = OrderType
    sys.modules["tradingplayground"] = mod


def _load_strategy(path):
    """Run the strategy file and return its Strategy class.

    The file is read as UTF-8 text and that text is compiled: the same text,
    read the same way, as the upload check read (tradingplayground.policy).
    Importing the file instead would let Python decode it first as a
    `# coding:` comment says, and with some codecs that turns a comment into
    code the check never saw. It would also trust a cached .pyc next to it."""
    with open(path, "rb") as f:
        text = f.read().decode("utf-8")
    code = compile(text, path, "exec", flags=0, dont_inherit=True)
    mod = types.ModuleType("user_strategy")
    mod.__file__ = path
    exec(code, mod.__dict__)
    if hasattr(mod, "STRATEGY"):
        return mod.STRATEGY
    for v in vars(mod).values():
        if isinstance(v, type) and issubclass(v, Strategy) and v is not Strategy:
            cls = v
    return cls


def _private_pipes():
    """Take the protocol off stdin/stdout before any strategy code runs.

    Returns (file to read requests from, fd to write replies to): private copies
    of the two pipes. The strategy is left with a stdin that is empty and a
    stdout that goes wherever stderr goes, so its print() is harmless."""
    requests = os.fdopen(os.dup(0), "r", encoding="utf-8", newline="\n")
    replies = os.dup(1)
    null = os.open(os.devnull, os.O_RDONLY)
    os.dup2(null, 0)
    os.close(null)
    os.dup2(2, 1)
    return requests, replies


def _parser():
    """Request parser: the C scanner itself where there is one, taken before
    any strategy code runs."""
    make = getattr(json.scanner, "c_make_scanner", None)
    if make is None:
        return json.loads
    scan = make(json.JSONDecoder())
    return lambda line: scan(line, 0)[0]


def main():
    requests, replies = _private_pipes()
    parse = _parser()
    # Everything used once strategy code exists is taken now, as a local: the
    # host's own functions, whatever a subclass defines or the module is made
    # to say later.
    step_fn, wake_fn = Strategy._run_step, Strategy._run_wake
    step_args, wake_args = _step_args, _wake_args
    step_args3, wake_args3 = _step_args3, _wake_args3
    kernel, metered, clean, reply = _kernel, _metered, _clean, _reply

    def send(text):
        data = text.encode("ascii")
        while data:
            data = data[os.write(replies, data):]

    # Before any strategy code exists, say which Python this is. The trusted
    # side goes on only if it is the Python that checked the upload: the same
    # grammar read the text, and the same meter will count it.
    send('{"host":{"python":[%d,%d]}}\n' % sys.version_info[:2])

    gc.disable()                                # rule 3: no finalizer runs between callbacks
    _install_shim()
    strat = _load_strategy(sys.argv[1])()
    meter = None                                # host-owned [D-C5], never on strat
    calls = 0
    while True:
        line = requests.readline()
        if not line:
            break
        msg = parse(line)
        kind = msg["type"]
        if kind == "start":
            strat.rng = Rng(msg["rng_seed"])
            if "metered" in msg:                # Phase C [D-C4]: presence = on
                m = msg["metered"] if isinstance(msg["metered"], dict) else {}
                meter = _Meter(m.get("ns_per_opcode", 10),
                               m.get("ns_per_c_call", 50))
            cfg = _Config(**msg.get("config", {}))
            if msg.get("config", {}).get("data_level") == 3:
                step_args, wake_args = step_args3, wake_args3   # observations list every order
            strat.config = cfg                  # as the kit does: usable from on_step too
            strat.agent_id = msg.get("agent_id")
            try:
                strat.on_start(cfg)
            except Exception:
                pass
            gc.disable()                        # whatever import or on_start did
            if msg.get("wakes"):                # L1: the engine asks what to wake us for
                send('{"hooks":%d}\n' % (_wake_mask(strat) & 7))
        elif kind in ("step", "wake"):
            # Nothing a strategy could have hooked runs out here: _kernel builds
            # the observation from the message, and empties the box (rule 2).
            box = [(step_fn, step_args, msg) if kind == "step" else (wake_fn, wake_args, msg)]
            calls += 1
            collect = calls % _COLLECT_EVERY == 0
            # A bug in the strategy skips this callback, not the match; _kernel
            # reports it as `error` (upload validation shows it to the author).
            if meter is None:
                data, err = kernel(strat, box, collect)
                send(reply(*clean(data), err=err))
            else:
                data, err, cost, cheat = metered(meter, strat, box, collect)
                send(reply(*clean(data), cost=cost, err=err, cheat=cheat))
        elif kind == "end":
            try:
                strat.on_end(msg.get("result"))
            except Exception:
                pass
            break


if __name__ == "__main__":
    main()
