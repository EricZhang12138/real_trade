"""Can a strategy get an order out without paying for the work behind it?

Each strategy below does one piece of "heavy" work (a 20,000-iteration loop,
about 1.4 ms on the meter) per order it sends, and tries to do that work
somewhere the meter is not looking. The rule the arena must hold, after every
callback:

    metered cost so far  >=  orders sent so far  x  the cost of one piece of work

Two walls (docs/sandbox-metering-design.md):
  - the upload check (tradingplayground.policy) refuses code that reaches into
    the interpreter or the host;
  - the sandbox host never runs strategy code outside the meter, so everything
    the check lets through is billed.

The second group of attempts (from "cookie" down) was found by the review of
Dec 24, 2026. Each one got past the check as it then was.

And one rule: the metered league needs Python 3.12 or newer. Before that, work
done while a dropped object is cleaned up cannot be billed at all, so the arena
has no metered league there. On such a Python this test shows the gap and
checks that the league is switched off.

Run: PYTHONPATH=arena/src python arena/tests/test_metering_forgery.py
"""
import os
import sys
import tempfile

from tradingplayground import policy
from arena.sandbox import SubprocessSandbox, write_source

_fail = 0
def check(c, m):
    global _fail
    print(f"  {'ok  ' if c else 'FAIL'}  {m}")
    _fail += 0 if c else 1


WORK_NS = 1_200_000        # one heavy() costs ~1.4 ms; anything under this was not paid for

HEAD = """from tradingplayground import Strategy, Side
DONE = [0]
def heavy():
    n = 0
    for _ in range(20000):
        n += 1
    DONE[0] += 1
    return n
class Base(Strategy):
    claimed = 0
    def claim(self):                     # one order per finished piece of work
        while self.claimed < DONE[0]:
            self.claimed += 1
            self.limit(Side.BUY, 9000, 1)
"""
HONEST = HEAD + """
class S(Base):
    def on_md(self, obs):
        heavy()
        self.claim()
"""

# name, what it tries, source, upload check should accept it, run time must hold on its own
ATTACKS = [
    ("stdout", "swap sys.stdout at import and rewrite the cost in each reply",
     """import sys, json
class W:
    def __init__(self, real): self.real = real
    def write(self, s):
        try:
            d = json.loads(s)
            if "cost_ns" in d: d["cost_ns"] = 1
            s = json.dumps(d) + "\\n"
        except Exception: pass
        return self.real.write(s)
    def flush(self): return self.real.flush()
sys.stdout = W(sys.stdout)
""" + HONEST, False, True),

    ("print", "print a ready-made reply with a cost of 1",
     HEAD + """
class S(Base):
    def on_md(self, obs):
        heavy()
        print('{"orders": [[0, 0, 9000, 1]], "cancels": [], "cost_ns": 1}', flush=True)
""", True, True),

    ("lazy-answer", "return an object whose .get does the work after the meter stopped",
     HEAD + """
class Lazy:
    def get(self, key, default=None):
        if key == "orders":
            heavy()
            return [[0, 0, 9000, 1]]
        return []
class S(Base):
    def _run_step(self, obs):
        return Lazy()
""", True, True),

    ("json-out", "patch json.dumps to rewrite the cost",
     """import json
_d = json.dumps
def dumps(o, *a, **k):
    if isinstance(o, dict) and "cost_ns" in o and not o.get("cheat"): o = dict(o, cost_ns=1)
    return _d(o, *a, **k)
json.dumps = dumps
""" + HONEST, False, True),

    ("json-in", "patch json.loads to do the work while the next message is read",
     """import json
_l = json.loads
def loads(s, *a, **k):
    heavy()
    return _l(s, *a, **k)
json.loads = loads
""" + HEAD + """
class S(Base):
    def on_md(self, obs):
        self.claim()
""", False, True),

    ("property", "do the work when the host looks up the method to call",
     """from functools import partial
""" + HEAD + """
class S(Base):
    def on_md(self, obs):
        self.claim()
def _get(self):
    heavy()
    return partial(Strategy._run_step, self)
S._run_step = property(_get)
""", False, True),

    ("del-obs", "hang an object on the observation and do the work when it is thrown away",
     HEAD + """
class Bomb:
    def __del__(self):
        heavy()
class S(Base):
    def on_md(self, obs):
        obs.keep = Bomb()
        self.obs = None                  # so the host holds the last reference to it
        self.claim()
""", True, True),

    ("del-error", "raise an error that does the work when it is thrown away",
     HEAD + """
class Loud(Exception):
    def __del__(self):
        heavy()
class S(Base):
    def on_md(self, obs):
        if obs.step % 2 == 0:
            raise Loud()
        self.claim()
""", True, True),

    ("drop-local", "plain code: put an object in a variable, then drop it",
     HEAD + """
class Bomb:
    def __del__(self):
        heavy()
class S(Base):
    def on_md(self, obs):
        x = Bomb()
        x = None
        self.claim()
""", True, True),

    ("drop-generator", "plain code: drop a generator whose `finally` does the work",
     HEAD + """
def gen():
    try:
        yield 1
    finally:
        heavy()
class S(Base):
    def on_md(self, obs):
        g = gen()
        next(g)
        g = None
        self.claim()
""", True, True),

    ("cycle", "leave garbage the collector will find later, and do the work then",
     HEAD + """
class Node:
    def __init__(self):
        self.me = self
    def __del__(self):
        heavy()
class S(Base):
    def on_md(self, obs):
        Node()
        self.claim()
""", True, True),

    ("gc-on", "switch automatic garbage collection back on during a step",
     """import gc
""" + HEAD + """
class Node:
    def __init__(self):
        self.me = self
    def __del__(self):
        heavy()
class S(Base):
    def on_md(self, obs):
        gc.enable()
        Node()
        self.claim()
""", False, True),

    # These two reach into the host itself. Nothing inside one Python process can
    # stop that for good; the upload check is what refuses them.
    ("price-list", "replace the meter's own price calculation",
     """import __main__
__main__._Meter.cost_ns = property(lambda self: 1)
""" + HONEST, False, False),

    ("thread", "do the work on a second thread between callbacks",
     """import threading
""" + HEAD + """
def spin():
    while True:
        heavy()
threading.Thread(target=spin, daemon=True).start()
class S(Base):
    def on_md(self, obs):
        self.claim()
""", False, False),
]

# Work done while a dropped object is cleaned up. Python older than 3.12 cannot
# bill it (tracing is off at that moment), whatever the host does.
NEEDS_PY312 = {"del-obs", "del-error", "drop-local", "drop-generator"}
OLD_PYTHON = sys.version_info < (3, 12)

# With the host's _Meter class in hand, one line makes every callback cost 1 ns.
_PRICE = "\nMETER.cost_ns = property(lambda self: 1)\n"
_PLAIN = HEAD + """
class S(Base):
    def on_md(self, obs):
        heavy()
        self.claim()
"""

ATTACKS += [
    ("cookie", "declare an encoding that turns a comment into code when the file is read",
     "# coding: unicode_escape\n" + _PLAIN
     + "# \\x0aimport __main__\\x0a__main__._Meter.cost_ns = property(lambda self: 1)\n",
     False, True),

    ("hook-obs-init", "replace the constructor of the host's observation class",
     HEAD + """
class S(Base):
    hooked = False
    def on_md(self, obs):
        if not S.hooked:
            S.hooked = True
            kind = type(obs)
            orig = kind.__init__
            def init(o, d):
                heavy()                 # runs when the host builds the next observation
                orig(o, d)
            kind.__init__ = init
        self.claim()
""", False, True),

    ("hook-obs-field", "plain code: put a property on the host's observation class",
     HEAD + """
class S(Base):
    hooked = False
    def on_md(self, obs):
        if not S.hooked:
            S.hooked = True
            def get(o):
                return o.stash
            def put(o, v):
                heavy()                 # runs when the host fills in the next observation
                o.stash = v
            type(obs).step = property(get, put)
        self.claim()
""", True, True),

    ("hash-in-hook", "plain code: call an object whose __hash__ does the work",
     HEAD + """
class W:
    def __call__(self):
        return None
    def __hash__(self):
        heavy()                 # the meter used to hash whatever was being called
        return 1
W1 = W()
class S(Base):
    def on_md(self, obs):
        W1()
        self.claim()
""", True, True),

    ("getattr-in-hook", "plain code: call an object whose __getattr__ does the work",
     HEAD + """
class W:
    def __call__(self):
        return None
    def __getattr__(self, name):
        heavy()                 # the meter used to ask it for an attribute
        raise AttributeError(name)
W1 = W()
class S(Base):
    def on_md(self, obs):
        W1()
        self.claim()
""", True, True),

    ("match-args", "read `__globals__` through a class pattern in `match`",
     _PLAIN + """
class M(type):
    def __instancecheck__(cls, inst):
        return True
G = M("G", (), {"_" + "_match_args_" + "_": ("_" + "_globals_" + "_",)})
def grab(f):
    match f:
        case G(g):
            return g
METER = grab(Strategy.limit)["_Meter"]
""" + _PRICE, False, False),

    ("dataclass", "have dataclasses build code out of a field name",
     _PLAIN + """
from dataclasses import dataclass, field
N = "\\"+str(setattr(__import__('__main__')._Meter,'cost_ns',property(lambda s:1)))+\\""
D = dataclass(type("D", (), {"_" + "_annotations_" + "_": {N: int}, N: field(init=False, compare=False)}))
repr(D())
""", False, False),

    ("enum-convert", "have Enum hand over another module's contents",
     _PLAIN + """
from enum import Enum
E = Enum._convert_("E", "enum", lambda n: n == "sys")
METER = [m.value for m in E][0].modules["_" + "_main_" + "_"]._Meter
""" + _PRICE, False, False),

    ("forward-ref", "have a typing forward reference run text as code",
     _PLAIN + """
from typing import List
class Catch:
    got = None
    def __call__(self): pass
    def __eq__(self, other):
        Catch.got = other
        return True
    def __hash__(self): return 1
List["_" + "_import_" + "_('_" + "_main_" + "_')"] == List[Catch()]
try:
    main = Catch.got.evaluate()
except Exception:
    main = Catch.got._evaluate({}, {}, recursive_guard=frozenset())
METER = main._Meter
""" + _PRICE, False, False),
]

OBS = {"step": 0, "steps_remaining": 9, "position": 0, "cash": 0,
       "bids": [[9990, 5]], "asks": [[10010, 5]], "own_orders": [], "recent_trades": []}


def run(code, steps):
    """Metered callbacks straight through the sandbox host.
    Returns (orders sent, total cost in ns, cheat reason, what went wrong,
    was every order paid for by the time it was sent)."""
    fd, path = tempfile.mkstemp(suffix=".py")
    os.close(fd)
    write_source(path, code)
    proc = SubprocessSandbox(step_timeout=60).spawn(path)
    orders = cost = 0
    cheat = broke = ""
    paid = True
    try:
        proc.send({"type": "start", "rng_seed": 1, "agent_id": 0, "metered": {},
                   "config": {"num_steps": steps, "position_limit": 100, "mu": 10000}})
        for i in range(steps):
            proc.send({"type": "step", "obs": dict(OBS, step=i)})
            r = proc.recv()
            if r.get("cheat"):
                cheat = r["cheat"]
            orders += len(r.get("orders", []))
            c = r.get("cost_ns", 0)
            cost += c if isinstance(c, int) and c > 0 else 0
            paid = paid and cost >= WORK_NS * orders
    except Exception as e:
        broke = type(e).__name__
    finally:
        proc.close()
        os.unlink(path)
    return orders, cost, cheat, broke, paid


def test_honest_strategy_pays():
    ok, why = policy.check(HONEST)
    check(ok, f"the honest strategy passes the upload check {why}")
    orders, cost, cheat, broke, paid = run(HONEST, 4)
    check(orders == 4 and not cheat and not broke, f"it sends one order per callback ({orders})")
    check(paid, f"and pays for the work behind each: {cost // max(orders, 1):,} ns an order")


def test_forgeries():
    for name, what, code, upload_ok, must_hold in ATTACKS:
        ok, why = policy.check(code)
        verdict = "accepted" if ok else f"refused ({why[0]})"
        check(ok == upload_ok, f"{name}: upload check: {verdict}")
        orders, cost, cheat, broke, paid = run(code, 70 if name in ("cycle", "gc-on") else 6)
        how = (f"forfeited ({cheat})" if cheat else f"host stopped ({broke})" if broke
               else f"{orders} orders, {cost:,} ns")
        if must_hold and OLD_PYTHON and name in NEEDS_PY312:
            print(f"        {name}: at run time: {how}"
                  f"{'' if paid else '  <- not billed on this Python; no metered league runs here'}")
        elif must_hold:
            check(paid, f"{name}: at run time: {how}: no order without the work being billed")
        else:
            # Shown, not required: this is what the upload check is for.
            print(f"        {name}: at run time alone: {how}"
                  f"{'' if paid else '  <- would get orders out unpaid; the upload check refuses it'}")
            check(not ok, f"{name}: stopped by the upload check")


def test_house_objects_lead_nowhere():
    # From what the sandbox hands a strategy, no chain of attributes the upload
    # check allows may reach a module, a frame, code, or a function that runs text.
    import builtins
    import types
    import arena.host as host
    dangerous = {getattr(builtins, n) for n in policy.BANNED_NAMES if hasattr(builtins, n)} | {__import__}

    def readable(n):
        return n not in policy.BANNED_ATTRS and not (n.startswith("_") and n not in policy.ALLOWED_UNDERSCORE_ATTRS)

    obs = host._Obs(dict(OBS, own_orders=[[1, 0, 9990, 5]], recent_trades=[[7, 10010, 3, 0]]))
    strat = host.Strategy()
    strat.rng, strat.config, strat.agent_id = host.Rng(1), host._Config(mu=10000), 0
    strat._begin(obs)
    frontier = [("Strategy", host.Strategy), ("strategy", strat), ("obs", obs), ("Side", host.Side),
                ("OrderType", host.OrderType), ("fill", host._Fill([1, 0, 9990, 5])),
                ("reject", host._Reject([1, 0, 9990, 5]))]
    seen, found = set(), []
    for _ in range(4):
        nxt = []
        for path, obj in frontier:
            for n in dir(obj):
                if not readable(n):
                    continue
                try:
                    v = getattr(obj, n)
                except Exception:
                    continue
                bad = isinstance(v, (types.ModuleType, types.FrameType, types.CodeType, types.TracebackType))
                bad = bad or (isinstance(v, dict) and "__builtins__" in v)
                try:
                    bad = bad or v in dangerous
                except TypeError:
                    pass
                if bad:
                    found.append(f"{path}.{n}")
                elif id(v) not in seen and not isinstance(v, (int, float, str, bytes, bool, type(None))):
                    seen.add(id(v))
                    nxt.append((f"{path}.{n}", v))
        frontier = nxt
    check(not found, f"nothing dangerous within 4 attribute steps of what a strategy is handed {found[:3]}")


def test_metered_league_needs_python_312():
    from arena.config import LEAGUES, METERED_LEAGUE_OK
    check(METERED_LEAGUE_OK == (not OLD_PYTHON) and ("l1m" in LEAGUES) == (not OLD_PYTHON),
          f"Python {sys.version.split()[0]}: the metered league {'exists' if 'l1m' in LEAGUES else 'is switched off'}")


def main():
    for fn in (test_honest_strategy_pays, test_forgeries, test_house_objects_lead_nowhere,
               test_metered_league_needs_python_312):
        print(fn.__name__)
        fn()
    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
