"""What code the arena accepts.

A strategy runs inside the same Python process as the code that hosts it and
measures how much work it does. So an uploaded strategy may use only a small,
plain part of Python: nothing that reaches into the interpreter, the host or
the operating system. ``check(source)`` says whether a file passes, and why not.

The arena runs this check on every upload and backtest. ``tp-run`` runs it too
and warns, so a strategy that works locally is not a surprise later.

This is a filter on the source text, not a proof. The arena's sandbox is still
the outer wall.
"""
import ast

MAX_SOURCE_BYTES = 200_000

# import X          -> X must be in MODULES
# from X import a   -> X must be in MODULES, or (X, a) allowed by NAMES
MODULES = {"math", "itertools", "heapq", "bisect"}
NAMES = {
    "tradingplayground": {"Strategy", "Side", "OrderType"},
    "collections": {"deque", "defaultdict", "Counter", "OrderedDict", "namedtuple"},
    "functools": {"lru_cache", "cache", "reduce", "partial"},
    "statistics": {"mean", "fmean", "median", "median_low", "median_high", "mode",
                   "stdev", "pstdev", "variance", "pvariance"},
    "dataclasses": {"dataclass", "field"},
    "enum": {"Enum", "IntEnum"},
    "typing": {"Any", "Optional", "Union", "List", "Dict", "Tuple", "Set", "Deque",
               "Iterable", "Iterator", "Sequence", "Callable", "NamedTuple",
               "Final", "Literal", "ClassVar"},
    "__future__": {"annotations"},
}

# Built-in names that run text as code, open files, or look things up by name.
BANNED_NAMES = {
    "eval", "exec", "compile", "open", "input", "breakpoint", "help", "exit", "quit",
    "copyright", "credits", "license", "globals", "locals", "vars", "dir",
    "getattr", "setattr", "delattr",
}
# Attributes that lead from an ordinary object into the interpreter's insides.
BANNED_ATTRS = {
    "gi_frame", "gi_code", "gi_yieldfrom", "cr_frame", "cr_code", "cr_await", "cr_origin",
    "ag_frame", "ag_code", "ag_await",
    "f_back", "f_builtins", "f_code", "f_globals", "f_locals", "f_trace",
    "tb_frame", "tb_next", "func_globals", "func_code",
}
# The only double-underscore attributes that may be read or called.
ALLOWED_DUNDER_ATTRS = {"__init__", "__name__"}
# The only double-underscore names that may be used as plain names.
ALLOWED_DUNDER_NAMES = {"__name__", "__slots__", "__all__", "__doc__", "__match_args__"}


def _dunder(name):
    return name.startswith("__")


class _Checker(ast.NodeVisitor):
    def __init__(self):
        self.problems = []

    def bad(self, node, what):
        self.problems.append((getattr(node, "lineno", 0), what))

    # ---- imports ----
    def visit_Import(self, node):
        for a in node.names:
            if a.name not in MODULES:
                self.bad(node, f"`import {a.name}` is not allowed")

    def visit_ImportFrom(self, node):
        mod = node.module or ""
        if node.level:
            self.bad(node, "relative imports are not allowed")
            return
        for a in node.names:
            if a.name == "*":
                self.bad(node, f"`from {mod} import *` is not allowed")
            elif mod in MODULES:
                if _dunder(a.name):
                    self.bad(node, f"`from {mod} import {a.name}` is not allowed")
            elif a.name not in NAMES.get(mod, ()):
                self.bad(node, f"`from {mod} import {a.name}` is not allowed")

    # ---- names and attributes ----
    def visit_Name(self, node):
        if node.id in BANNED_NAMES:
            self.bad(node, f"`{node.id}` is not allowed")
        elif _dunder(node.id) and node.id not in ALLOWED_DUNDER_NAMES:
            self.bad(node, f"the name `{node.id}` is not allowed")

    def _attr(self, node, name):
        if name in BANNED_ATTRS or (_dunder(name) and name not in ALLOWED_DUNDER_ATTRS):
            self.bad(node, f"the attribute `.{name}` is not allowed")

    def visit_Attribute(self, node):
        self._attr(node, node.attr)
        self.generic_visit(node)

    def visit_MatchClass(self, node):          # case Foo(attr=...) reads attributes by name
        for name in node.kwd_attrs:
            self._attr(node, name)
        self.generic_visit(node)

    def visit_Global(self, node):
        for name in node.names:
            if name in BANNED_NAMES or (_dunder(name) and name not in ALLOWED_DUNDER_NAMES):
                self.bad(node, f"the name `{name}` is not allowed")

    visit_Nonlocal = visit_Global


def check(source):
    """Is this strategy source acceptable to the arena?

    Returns ``(ok, problems)``: ``problems`` is a list of plain sentences, each
    starting with its line number, e.g. ``"line 3: `import os` is not allowed"``.
    """
    if not isinstance(source, str):
        return False, ["the strategy must be text"]
    if len(source.encode("utf-8", "replace")) > MAX_SOURCE_BYTES:
        return False, [f"the file is larger than {MAX_SOURCE_BYTES // 1000} kB"]
    try:
        tree = ast.parse(source)
    except SyntaxError as e:
        return False, [f"line {e.lineno or 0}: syntax error: {e.msg}"]
    except (ValueError, RecursionError, MemoryError) as e:
        return False, [f"the file could not be read as Python ({type(e).__name__})"]
    c = _Checker()
    try:
        c.visit(tree)
    except RecursionError:
        return False, ["the code is nested too deeply"]
    seen, out = set(), []
    for line, what in sorted(c.problems):
        msg = f"line {line}: {what}"
        if msg not in seen:
            seen.add(msg)
            out.append(msg)
    return (not out), out


def allowed_imports():
    """The imports a strategy may use, as text for a help message."""
    named = [f"from {m} import {', '.join(sorted(n))}" for m, n in sorted(NAMES.items())
             if m != "__future__"]
    return [f"import {m}" for m in sorted(MODULES)] + named
