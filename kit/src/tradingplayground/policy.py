"""What code the arena accepts.

A strategy runs inside the same Python process as the code that hosts it and
measures how much work it does. So an uploaded strategy may use only a small,
plain part of Python: nothing that reaches into the interpreter, the host or
the operating system. ``check(source)`` says whether a file passes, and why not.

The arena runs this check on every upload and backtest. ``tp-run`` runs it too
and warns, so a strategy that works locally is not a surprise later.

The rules, and what each one is for (docs/sandbox-metering-design.md):

- A short list of imports. Every entry was read for trapdoors: nothing on it
  turns text into code or looks an attribute up by a name given as text.
  ``dataclasses`` and ``typing`` are not on it because both do.
- No attribute whose name starts with an underscore (a few harmless ones
  excepted). Python keeps its insides, and the standard library keeps its
  trapdoors, behind such names: ``f.__globals__``, ``Enum._convert_``.
- No way to read an attribute by a name the check cannot see: ``getattr``,
  ``"{0.__class__}".format(x)``, positional class patterns in ``match``.
- The text is the program: it is checked as text and the arena runs that same
  text, so a file may not declare another encoding.

This is a filter on the source text, not a proof. The arena's sandbox is still
the outer wall.
"""
import ast
import re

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
    "enum": {"Enum", "IntEnum", "auto"},
    "__future__": {"annotations"},
}
# Asked for often enough to deserve a reason.
_WHY_NOT = {
    "typing": "type hints work without it: `list[int]`, `int | None`",
    "dataclasses": "write the class by hand, or use `namedtuple`",
}

# Built-in names that run text as code, open files, or look things up by name.
BANNED_NAMES = {
    "eval", "exec", "compile", "open", "input", "breakpoint", "help", "exit", "quit",
    "copyright", "credits", "license", "globals", "locals", "vars", "dir",
    "getattr", "setattr", "delattr",
}
# Public attributes that are still a way in.
BANNED_ATTRS = {
    # a generator, a coroutine or a traceback hands out the frame it runs in
    "gi_frame", "gi_code", "gi_yieldfrom", "cr_frame", "cr_code", "cr_await", "cr_origin",
    "ag_frame", "ag_code", "ag_await", "tb_frame", "tb_next",
    # a frame hands out everything
    "f_back", "f_builtins", "f_code", "f_globals", "f_locals", "f_trace",
    "f_trace_lines", "f_trace_opcodes", "f_lineno", "f_generator",
    "func_globals", "func_code",
    # "{0.__class__}".format(x) reads the attributes named inside the text
    "format", "format_map",
}
# The only attributes that may start with an underscore: the two everyone needs
# and what a namedtuple calls its own methods.
ALLOWED_UNDERSCORE_ATTRS = {"__init__", "__name__",
                            "_replace", "_asdict", "_make", "_fields", "_field_defaults"}
# The only double-underscore names that may be used as plain names.
ALLOWED_DUNDER_NAMES = {"__name__", "__slots__", "__all__", "__doc__"}

# PEP 263: an encoding declaration is a comment like this on line 1 or 2.
_COOKIE = re.compile(r"^[ \t\f]*#.*?coding[:=][ \t]*([-\w.]+)")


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
            self._binds(node, a.asname)

    def visit_ImportFrom(self, node):
        mod = node.module or ""
        if node.level:
            self.bad(node, "relative imports are not allowed")
            return
        why = f" ({_WHY_NOT[mod]})" if mod in _WHY_NOT else ""
        for a in node.names:
            if a.name == "*":
                self.bad(node, f"`from {mod} import *` is not allowed")
            elif mod in MODULES:
                if a.name.startswith("_"):
                    self.bad(node, f"`from {mod} import {a.name}` is not allowed")
            elif a.name not in NAMES.get(mod, ()):
                self.bad(node, f"`from {mod} import {a.name}` is not allowed{why}")
            self._binds(node, a.asname)

    # ---- names ----
    def visit_Name(self, node):
        if node.id in BANNED_NAMES:
            self.bad(node, f"`{node.id}` is not allowed")
        elif _dunder(node.id) and node.id not in ALLOWED_DUNDER_NAMES:
            self.bad(node, f"the name `{node.id}` is not allowed")
        elif node.id == "__name__" and not isinstance(node.ctx, ast.Load):
            self.bad(node, "`__name__` may be read, not changed")

    def _binds(self, node, name):
        """A name given to something by a statement that is not an assignment
        (`import x as NAME`, `except E as NAME`, a parameter, a class)."""
        if isinstance(name, str) and _dunder(name):
            self.bad(node, f"the name `{name}` is not allowed")

    def visit_arg(self, node):
        self._binds(node, node.arg)
        self.generic_visit(node)

    def visit_ExceptHandler(self, node):
        self._binds(node, node.name)
        self.generic_visit(node)

    def visit_ClassDef(self, node):
        self._binds(node, node.name)
        self.generic_visit(node)

    def visit_MatchAs(self, node):
        self._binds(node, node.name)
        self.generic_visit(node)

    def visit_MatchStar(self, node):
        self._binds(node, node.name)
        self.generic_visit(node)

    def visit_MatchMapping(self, node):
        self._binds(node, node.rest)
        self.generic_visit(node)

    def visit_TypeVar(self, node):             # def f[T](): ...   (Python 3.12+)
        self._binds(node, node.name)
        self.generic_visit(node)

    visit_ParamSpec = visit_TypeVarTuple = visit_TypeVar

    def visit_Global(self, node):
        for name in node.names:
            if name in BANNED_NAMES or (_dunder(name) and name not in ALLOWED_DUNDER_NAMES):
                self.bad(node, f"the name `{name}` is not allowed")

    visit_Nonlocal = visit_Global

    # ---- attributes ----
    def _attr(self, node, name):
        if name in ("format", "format_map"):
            self.bad(node, f"the attribute `.{name}` is not allowed (to lay out text, use an f-string)")
        elif name in BANNED_ATTRS:
            self.bad(node, f"the attribute `.{name}` is not allowed")
        elif name.startswith("_") and name not in ALLOWED_UNDERSCORE_ATTRS:
            self.bad(node, f"the attribute `.{name}` is not allowed "
                           "(attribute names may not start with an underscore)")

    def visit_Attribute(self, node):
        self._attr(node, node.attr)
        if node.attr in ALLOWED_UNDERSCORE_ATTRS and not isinstance(node.ctx, ast.Load):
            self.bad(node, f"the attribute `.{node.attr}` may be read or called, not changed")
        self.generic_visit(node)

    def visit_MatchClass(self, node):
        # `case Point(a, b)` reads the attributes named in Point.__match_args__,
        # which is data the check cannot see. `case Point(x=a, y=b)` names them.
        if node.patterns:
            self.bad(node, "a class pattern may not have positional parts "
                           "(write `case Point(x=a, y=b)`, or `case int() as n`)")
        for name in node.kwd_attrs:
            self._attr(node, name)
        self.generic_visit(node)

    # ---- async: a strategy has no use for it ----
    def _async(self, node):
        self.bad(node, "`async` and `await` are not allowed")
        self.generic_visit(node)

    visit_AsyncFunctionDef = visit_AsyncFor = visit_AsyncWith = visit_Await = _async

    def visit_comprehension(self, node):
        if node.is_async:
            self.bad(node.target, "`async` and `await` are not allowed")
        self.generic_visit(node)


def _encoding_problem(source):
    """The arena runs the text it checked. Python, reading the same text from a
    file, would first decode it the way a `# coding:` comment on line 1 or 2
    says, and with some codecs that turns a comment into code. So such a
    comment may only say utf-8."""
    for n, line in enumerate(re.split(r"\r\n|\r|\n", source, maxsplit=2)[:2], 1):
        m = _COOKIE.match(line)
        if m and m.group(1).lower().replace("_", "-") not in ("utf-8", "utf8"):
            return f"line {n}: the file must be UTF-8 (it declares `{m.group(1)[:20]}`)"
    return None


def check(source):
    """Is this strategy source acceptable to the arena?

    Returns ``(ok, problems)``: ``problems`` is a list of plain sentences, each
    starting with its line number, e.g. ``"line 3: `import os` is not allowed"``.
    """
    if not isinstance(source, str):
        return False, ["the strategy must be text"]
    try:
        size = len(source.encode("utf-8"))
    except UnicodeEncodeError:
        return False, ["the file is not valid UTF-8 text"]
    if size > MAX_SOURCE_BYTES:
        return False, [f"the file is larger than {MAX_SOURCE_BYTES // 1000} kB"]
    if source.startswith("\ufeff"):
        return False, ["line 1: the file starts with a byte-order mark; save it as plain UTF-8"]
    problem = _encoding_problem(source)
    if problem:
        return False, [problem]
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


def read_source(path):
    """The text of a strategy file as the arena would take it: UTF-8, exactly.
    Returns ``(text, None)`` or ``(None, problem)``."""
    with open(path, "rb") as f:
        raw = f.read()
    try:
        return raw.decode("utf-8"), None
    except UnicodeDecodeError:
        return None, "the file is not valid UTF-8 text"


def allowed_imports():
    """The imports a strategy may use, as text for a help message."""
    named = [f"from {m} import {', '.join(sorted(n))}" for m, n in sorted(NAMES.items())
             if m != "__future__"]
    return [f"import {m}" for m in sorted(MODULES)] + named
