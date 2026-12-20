"""Load a canonical match log (JSONL) for research.

Returns (header, steps). The header has engine/seed/config + log_hash. Each step
is a dict: t, fair, b (bids), a (asks), x (trades), r (rejects). Prices and
quantities are integers (ticks). See GUIDE.md for the field layout.
"""
import json


def load(path):
    with open(path) as f:
        header = json.loads(f.readline())
        steps = [json.loads(line) for line in f if line.strip()]
    # Drop the trailing result record (no "t") from the per-step list.
    result = next((s for s in steps if "result" in s), None)
    steps = [s for s in steps if "t" in s]
    return header, steps, result
