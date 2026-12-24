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
from collections import deque, defaultdict
from dataclasses import dataclass, field
from functools import lru_cache
from statistics import mean
from typing import Optional
from tradingplayground import Strategy, Side

@dataclass
class Level:
    px: int
    qty: int = 0
    tags: list = field(default_factory=list)

class S(Strategy):
    def __init__(self):
        super().__init__()
        self.window = deque(maxlen=20)
        self._private = defaultdict(int)

    def on_step(self, obs):
        if obs.others_mid is not None:
            self.window.append(obs.others_mid)
        if len(self.window) > 3 and self.position < 10:
            avg = int(mean(self.window))
            name = type(self).__name__
            self.limit(Side.BUY, avg - int(math.sqrt(400)), 1)
""",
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
    "typing.get_type_hints (runs text as code)": "from typing import get_type_hints\n",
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
        return n not in policy.BANNED_ATTRS and not (n.startswith("__") and n not in policy.ALLOWED_DUNDER_ATTRS)

    frontier = [(m, importlib.import_module(m)) for m in sorted(policy.MODULES)]
    for m, names in sorted(policy.NAMES.items()):
        if m in ("__future__", "tradingplayground"):
            continue
        mod = importlib.import_module(m)
        frontier += [(f"{m}:{n}", getattr(mod, n)) for n in sorted(names) if hasattr(mod, n)]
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
                     f"{roots} allowed imports {found[:3]}")


def main():
    for t in (test_accepts_ordinary_strategies, test_refuses_what_reaches_into_the_interpreter,
              test_allowed_imports_lead_nowhere):
        print(t.__name__)
        t()
    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
