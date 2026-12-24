"""Deterministic compute metering for Tier L1 Phase C [D-C1].

Counts the work a strategy callback actually does — executed Python bytecodes
plus a surcharge per C call (so pushing work into builtins is not a free
lunch) — and converts it to virtual nanoseconds:

    cost_ns = opcodes * ns_per_opcode + c_calls * ns_per_c_call

Mechanism: ``sys.monitoring`` INSTRUCTION + CALL events on CPython >= 3.12;
``sys.settrace`` opcode events + ``sys.setprofile`` c_call events below.
The legacy path is NOT usable on 3.12+: setting ``f_trace_opcodes`` during a
'call' event instruments the code object only for *subsequent* entries there,
so the first traced call of each code object under-counts — and the
instrumentation persists on the code object, leaking state across runs.
``sys.monitoring`` with global events counts identically from the first call.

Deterministic for deterministic code: the same strategy on the same CPython
version in the same environment always counts the same. Counts are
*environment-canonical* [D-C2]: native kit types and the arena's pure-Python
sandbox shim execute different bytecode for the same source, so the sandbox
host is the canonical league meter; this module is the identical algorithm for
local development. Hook callbacks are never themselves counted (CPython
suppresses nested events).

Real-time overhead is large (every instruction fires a Python callback) —
fine for match-sized runs; virtual time is unaffected.

On Python older than 3.12 this is an estimate only: the interpreter switches
tracing off while it cleans up a dropped object, so work done in a __del__ (or
in a generator's ``finally`` when the generator is dropped) is not counted.
The arena runs its metered league only on 3.12 or newer for that reason.
"""
import sys
import types

_USE_MONITORING = sys.version_info >= (3, 12)
_FUNCTION, _METHOD = types.FunctionType, types.MethodType


class OpcodeMeter:
    """Meter one callback at a time via ``measure()``; read ``cost_ns`` after."""

    def __init__(self, ns_per_opcode=10, ns_per_c_call=50):
        self.ns_per_opcode = int(ns_per_opcode)
        self.ns_per_c_call = int(ns_per_c_call)
        self.opcodes = 0
        self.c_calls = 0

    @property
    def cost_ns(self):
        return self.opcodes * self.ns_per_opcode + self.c_calls * self.ns_per_c_call

    if _USE_MONITORING:

        def measure(self, fn, *args, **kwargs):
            global _active
            self.opcodes = 0
            self.c_calls = 0
            _ensure_registered()
            _active = self
            _mon.set_events(_TOOL, _EVENTS)
            try:
                return fn(*args, **kwargs)
            finally:
                _mon.set_events(_TOOL, 0)
                _active = None

    else:

        def _trace(self, frame, event, arg):
            if event == "call":
                frame.f_trace_opcodes = True
            elif event == "opcode":
                self.opcodes += 1
            return self._trace

        def _profile(self, frame, event, arg):
            if event == "c_call":
                self.c_calls += 1

        def measure(self, fn, *args, **kwargs):
            self.opcodes = 0
            self.c_calls = 0
            sys.setprofile(self._profile)
            sys.settrace(self._trace)
            try:
                return fn(*args, **kwargs)
            finally:
                sys.settrace(None)
                sys.setprofile(None)


if _USE_MONITORING:
    from sys import monitoring as _mon

    _TOOL = _mon.PROFILER_ID
    _EVENTS = _mon.events.INSTRUCTION | _mon.events.CALL
    _registered = False
    _active = None  # the meter currently measuring (engine is single-threaded)

    def _on_instr(code, offset):
        m = _active
        if m is not None:
            m.opcodes += 1

    def _on_call(code, offset, callable_, arg0):
        m = _active
        # A Python function's instructions are counted as they run; anything
        # else that is called pays the surcharge for a C call. Told apart by
        # exact type: asking the object (hasattr) would run its own code here,
        # where nothing is counted.
        if m is not None:
            kind = type(callable_)
            if not (kind is _FUNCTION or (kind is _METHOD and type(callable_.__func__) is _FUNCTION)):
                m.c_calls += 1

    def _ensure_registered():
        global _registered
        if not _registered:
            _mon.use_tool_id(_TOOL, "tp-meter")
            _mon.register_callback(_TOOL, _mon.events.INSTRUCTION, _on_instr)
            _mon.register_callback(_TOOL, _mon.events.CALL, _on_call)
            _registered = True
