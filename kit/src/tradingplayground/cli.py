"""`tp-run` — run a strategy file against the house bots."""
import argparse
import importlib.util
import statistics
import sys

from . import policy
from .strategy import Strategy
from .runner import run_match


def _load_strategy(path):
    spec = importlib.util.spec_from_file_location("user_strategy", path)
    if spec is None or spec.loader is None:
        raise SystemExit(f"cannot load {path}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    # Prefer an explicit STRATEGY symbol, else the last Strategy subclass defined.
    if hasattr(mod, "STRATEGY"):
        return mod.STRATEGY
    cands = [v for v in vars(mod).values()
             if isinstance(v, type) and issubclass(v, Strategy) and v is not Strategy]
    if not cands:
        raise SystemExit(f"no Strategy subclass found in {path}")
    return cands[-1]


def _print_standings(result):
    print(result)
    print(f"  {'rank':<4} {'name':<12} {'pos':>6} {'pnl':>12}")
    for o in result.standings:
        marker = " <- you" if o.name == "you" else ""
        print(f"  {o.rank:<4} {o.name:<12} {o.position:>6} {o.pnl:>12}{marker}")


def main(argv=None):
    p = argparse.ArgumentParser(prog="tp-run", description="Run a strategy against the house bots.")
    p.add_argument("strategy", help="path to a .py file defining a Strategy subclass")
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--steps", type=int, default=2000)
    p.add_argument("--matches", type=int, default=1, help="run K seeds and summarize")
    p.add_argument("--out", default=None, help="write the full canonical log (JSONL)")
    p.add_argument("--data-level", type=int, choices=(1, 2, 3), default=2,
                   help="how much of the book you are shown: 1 best bid and ask, 2 every price, 3 every order")
    args = p.parse_args(argv)

    # The arena accepts only a plain part of Python. Say so now, not at upload.
    text, problem = policy.read_source(args.strategy)
    ok, problems = policy.check(text) if problem is None else (False, [problem])
    if not ok:
        print("note: the arena would refuse this file (it still runs here):", file=sys.stderr)
        for p in problems[:5]:
            print(f"  {p}", file=sys.stderr)

    Strat = _load_strategy(args.strategy)

    if args.matches <= 1:
        _print_standings(run_match(Strat, seed=args.seed, steps=args.steps, out=args.out,
                                   data_level=args.data_level))
        return 0

    pnls = []
    for i in range(args.matches):
        pnls.append(run_match(Strat, seed=args.seed + i, steps=args.steps, data_level=args.data_level).pnl)
    print(f"{args.matches} matches (seeds {args.seed}..{args.seed + args.matches - 1}):")
    print(f"  mean pnl   = {statistics.mean(pnls):.0f}")
    print(f"  median pnl = {statistics.median(pnls):.0f}")
    print(f"  worst      = {min(pnls)}")
    print(f"  profitable = {sum(x > 0 for x in pnls) / args.matches:.0%} of matches")
    return 0


if __name__ == "__main__":
    sys.exit(main())
