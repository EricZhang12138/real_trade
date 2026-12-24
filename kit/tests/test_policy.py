"""What code the arena accepts (tradingplayground.policy). Zero external deps.
Run: python kit/tests/test_policy.py
"""
import builtins
import importlib
import pathlib
import sys
import types

from tradingplayground import policy

HERE = pathlib.Path(__file__).resolve().parent
_fail = 0
def check(cond, msg):
    global _fail
    print(f"  {'ok  ' if cond else 'FAIL'}  {msg}")
    if not cond:
        _fail += 1


ALLOWED = {
    "the kit's example": (HERE.parent / "examples" / "example_strategy.py").read_text(),
    "the reactive example": (HERE.parent / "examples" / "reactive_maker.py").read_text(),
    "ordinary tools": """import math
import heapq
from collections import deque, defaultdict, namedtuple
from enum import Enum, auto
from functools import lru_cache
from statistics import mean
from tradingplayground import Strategy, Side

Level = namedtuple("Level", "px qty")

class Mode(Enum):
    QUIET = auto()
    BUSY = auto()

class S(Strategy):
    def __init__(self):
        super().__init__()
        self.window: deque[int] = deque(maxlen=20)
        self.seen = defaultdict(int)
        self.best: Level | None = None

    def __repr__(self):
        return f"S({len(self.window)})"

    def on_step(self, obs):
        if obs.others_mid is not None:
            self.window.append(obs.others_mid)
        match obs.position:
            case int() as p if p > 50:
                return
            case _:
                pass
        if len(self.window) > 3 and self.position < 10:
            avg = int(mean(self.window))
            name = type(self).__name__
            self.best = Level(avg, 1)._replace(qty=2)
            note = f"{name} quotes {avg:>8} in mode {Mode.BUSY.name}"
            self.limit(Side.BUY, avg - int(math.sqrt(400)), self.best.qty)
""",
    "a utf-8 declaration": "# -*- coding: utf-8 -*-\nx = 1\n",
    "the word coding in a comment further down": "x = 1\ny = 2\n# coding: latin-1 is not a declaration here\n",
}

REFUSED = {
    "import sys": "import sys\n",
    "import os": "import os\n",
    "the host module": "import __main__\n",
    "threads": "import threading\n",
    "from os import": "from os import path\n",
    "a whole Python module with other modules inside": "import statistics\n",
    "star import": "from collections import *\n",
    "relative import": "from . import x\n",
    "operator.attrgetter": "from operator import attrgetter\n",
    "__class__": "x = ().__class__\n",
    "__subclasses__": "x = object.__subclasses__()\n",
    "__globals__": "def f(): pass\ng = f.__globals__\n",
    "__traceback__": "try:\n    1/0\nexcept Exception as e:\n    t = e.__traceback__\n",
    "__dict__": "class A: pass\nd = A.__dict__\n",
    "getattr": "g = getattr(object, 'x', None)\n",
    "setattr": "setattr(object, 'x', 1)\n",
    "eval": "eval('1')\n",
    "exec": "exec('x = 1')\n",
    "compile": "compile('1', 'f', 'eval')\n",
    "open": "open('f')\n",
    "globals": "g = globals()\n",
    "vars": "v = vars()\n",
    "__builtins__": "b = __builtins__\n",
    "__import__": "m = __import__('os')\n",
    "eval in fullwidth letters": "ｅｖａｌ('1')\n",
    "an attribute read through match": "def f(x):\n    match x:\n        case object(__globals__=g):\n            return g\n",
    "a generator's frame": "def f():\n    yield 1\nfr = f().gi_frame\n",
    "frame globals": "def f(fr):\n    return fr.f_globals\n",
    "a syntax error": "def oops(:\n",
    "not text": None,
    # Added after the Dec 24 review: each of these was a way around the check.
    "typing (its forward references run text as code)": "from typing import List\n",
    "dataclasses (builds code from field names)": "from dataclasses import dataclass\n",
    "a private attribute": "class A:\n    def f(self):\n        return self._x\n",
    "Enum._convert_ (reads and writes another module)": "from enum import Enum\nE = Enum._convert_('E', 'sys', len)\n",
    "a private name from an allowed module": "from heapq import _siftup\n",
    "str.format (reads attributes named in the text)": "s = '{0.__class__}'.format(1)\n",
    "str.format_map": "s = '{x.__class__}'.format_map({'x': 1})\n",
    "a positional class pattern": "def f(x):\n    match x:\n        case G(g):\n            return g\n",
    "__match_args__": "class G:\n    __match_args__ = ('__globals__',)\n",
    "an encoding declaration": "# coding: unicode_escape\nx = 1\n",
    "an encoding declaration on line 2": "#!/usr/bin/env python\n# -*- coding: latin-1 -*-\nx = 1\n",
    "an encoding declaration after a bare carriage return": "# hello\r# vim: set fileencoding=unicode_escape :\rx = 1\n",
    "a byte-order mark": "\ufeffx = 1\n",
    "text that is not UTF-8": "x = '\ud800'\n",
    "async def": "async def f():\n    pass\n",
    "changing __name__": "__name__ = '__main__'\n",
    "changing __init__ on a class": "class A:\n    pass\nA.__init__ = None\n",
    "import as a double-underscore name": "import math as __builtins__\n",
    "except as a double-underscore name": "try:\n    pass\nexcept Exception as __x__:\n    pass\n",
    "a double-underscore parameter": "def f(__class__):\n    pass\n",
    "a traceback's frame": "class C:\n    def __exit__(self, t, e, tb):\n        return tb.tb_frame\n",
    "a frame's line number (it can be set)": "def f(fr):\n    fr.f_lineno = 1\n",
}


def test_accepts_ordinary_strategies():
    for name, src in ALLOWED.items():
        ok, why = policy.check(src)
        check(ok, f"accepts {name} {why}")


def test_refuses_what_reaches_into_the_interpreter():
    for name, src in REFUSED.items():
        ok, why = policy.check(src)
        check(not ok and why, f"refuses {name}: {why[0] if why else ''}")
    ok, why = policy.check("x = 1\n" * 60_000)
    check(not ok, f"refuses a file that is too large: {why[0]}")
    ok, why = policy.check("import os\nimport sys\n")
    check(why == ["line 1: `import os` is not allowed", "line 2: `import sys` is not allowed"],
          "every problem is reported, with its line")


def test_allowed_imports_lead_nowhere():
    # From everything a strategy may import, no chain of attributes the check
    # lets it read may reach a module, a frame, code, or a function that runs
    # text or opens files. Checked on whichever Python runs this.
    dangerous = {getattr(builtins, n) for n in policy.BANNED_NAMES if hasattr(builtins, n)} | {__import__}

    def readable(n):
        return n not in policy.BANNED_ATTRS and not (n.startswith("_") and n not in policy.ALLOWED_UNDERSCORE_ATTRS)

    frontier = [(m, importlib.import_module(m)) for m in sorted(policy.MODULES)]
    for m, names in sorted(policy.NAMES.items()):
        if m in ("__future__", "tradingplayground"):
            continue
        mod = importlib.import_module(m)
        frontier += [(f"{m}:{n}", getattr(mod, n)) for n in sorted(names) if hasattr(mod, n)]
    # ... and from every built-in name it may use, and the kinds of object the
    # language itself hands out (a generator, a caught error and its traceback).
    frontier += [(f"builtins:{n}", getattr(builtins, n)) for n in sorted(dir(builtins))
                 if n not in policy.BANNED_NAMES and not n.startswith("_")]
    frontier += [(f"a {type(v).__name__}", v) for v in _language_objects()]
    roots = len(frontier)
    seen, found = set(), []
    for _ in range(4):
        nxt = []
        for path, obj in frontier:
            try:
                names = dir(obj)
            except Exception:
                continue
            for n in names:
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
    check(not found, f"Python {sys.version.split()[0]}: nothing dangerous within 4 attribute steps of "
                     f"{roots} things a strategy can name {found[:3]}")


def _language_objects():
    """Objects a strategy gets from the language, not from an import."""
    import collections, enum, functools

    def gen():
        yield 1
    g = gen()
    next(g)
    try:
        1 / 0
    except ZeroDivisionError as e:
        err, tb = e, e.__traceback__          # __exit__ is handed a traceback like this one
    try:
        ().nope
    except AttributeError as e:
        attr_err = e
    P = collections.namedtuple("P", "x y")
    E = enum.Enum("E", "A B")

    class C:
        @property
        def p(self):
            return 1

        def m(self):
            return 2

    @functools.lru_cache(maxsize=4)
    def cached(x):
        return x
    return [g, err, tb, attr_err, P, P(1, 2), E, E.A, C, C(), C().m, C.__dict__["p"], cached,
            functools.partial(cached, 1), lambda: 0, collections.Counter("ab"), super(C, C()),
            memoryview(b"ab"), type("T", (), {}), iter([1]), range(3), slice(1), 1 .bit_length]


def test_no_interpreter_object_is_left_readable():
    # The attributes through which a generator, coroutine or traceback hands
    # out its frame, and a frame hands out the rest, must all be refused by
    # name. Looked up on the Python running this, so a new one (3.14 added
    # frame.f_generator) fails here instead of being missed.
    async def co():
        pass

    async def agen():
        yield 1

    def gen():
        yield sys._getframe()
    g = gen()
    frame = next(g)
    c, ag = co(), agen()
    try:
        1 / 0
    except ZeroDivisionError as e:
        tb = e.__traceback__
    internal = (types.FrameType, types.CodeType, types.TracebackType, types.ModuleType,
                types.GeneratorType, types.CoroutineType, types.AsyncGeneratorType)
    import warnings
    missed = []
    for obj in (g, c, ag, tb, frame, frame.f_code):
        for n in dir(obj):
            if n.startswith("_") or n in policy.BANNED_ATTRS:
                continue
            try:
                with warnings.catch_warnings():
                    warnings.simplefilter("ignore")
                    v = getattr(obj, n)
            except Exception:
                continue
            if isinstance(v, internal) or (isinstance(v, dict) and "__builtins__" in v):
                missed.append(f"{type(obj).__name__}.{n}")
    c.close()
    check(not missed, f"Python {sys.version.split()[0]}: every way from a generator, coroutine, traceback "
                      f"or frame to a frame, code or module is refused by name {missed}")
    for n in ("f_lineno", "f_trace", "f_trace_lines", "f_trace_opcodes"):   # these can be *set* on a frame
        check(n in policy.BANNED_ATTRS, f"frame.{n} is refused")


def test_reads_a_file_as_the_arena_would():
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        p = pathlib.Path(d) / "s.py"
        p.write_bytes(b"# coding: unicode_escape\nx = 1\n# \\x0aimport os\n")
        text, problem = policy.read_source(str(p))
        ok, why = policy.check(text)
        check(problem is None and not ok and "UTF-8" in why[0],
              f"a file that declares another encoding is refused: {why[0] if why else ''}")
        tree_names = [type(n).__name__ for n in __import__("ast").walk(__import__("ast").parse(text))]
        check("Import" not in tree_names, "and the check reads it as the arena runs it: the hidden line is a comment")
        p.write_bytes(b"x = '\xff'\n")
        text, problem = policy.read_source(str(p))
        check(text is None and problem, f"a file that is not UTF-8 is refused: {problem}")


def main():
    for t in (test_accepts_ordinary_strategies, test_refuses_what_reaches_into_the_interpreter,
              test_allowed_imports_lead_nowhere, test_no_interpreter_object_is_left_readable,
              test_reads_a_file_as_the_arena_would):
        print(t.__name__)
        t()
    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
