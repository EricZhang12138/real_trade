"""Reconstruct per-seat profit-over-time from a canonical match log for the
match page. Replays trades (buyer/seller) against each step's fair price."""
import json


def load_log(path):
    header, steps, result = None, [], None
    with open(path) as f:
        header = json.loads(f.readline())
        for line in f:
            line = line.strip()
            if not line:
                continue
            rec = json.loads(line)
            if "t" in rec:
                steps.append(rec)
            elif "result" in rec:
                result = rec
    return header, steps, result


def pnl_series(steps, seats):
    """seats: iterable of seat ids. Returns (fair[], {seat: pnl[]})."""
    pos = {s: 0 for s in seats}
    cash = {s: 0 for s in seats}
    fair, series = [], {s: [] for s in seats}
    for rec in steps:
        f = rec["fair"]
        fair.append(f)
        for _seq, px, qty, buyer, seller in rec["x"]:
            if buyer in pos:
                pos[buyer] += qty
                cash[buyer] -= px * qty
            if seller in pos:
                pos[seller] -= qty
                cash[seller] += px * qty
        for s in seats:
            series[s].append(cash[s] + pos[s] * f)
    return fair, series
