"""L1 wake-ups (docs/l1-event-wakeups-design.md) through the real sandbox:
on_trade / on_fill / on_reject are opt-in, metered, tamper-checked, and pay off.

Run: PYTHONPATH=arena/src python arena/tests/test_l1_wakeups.py
"""
import os
import pathlib
import sys
import tempfile

from tradingplayground import Side, Strategy, default_config, run_l1_match, run_match
from arena.sandbox import SubprocessSandbox
from arena.worker import RemoteStrategy, run_one_l1_match

HERE = pathlib.Path(__file__).resolve().parent
_fail = 0
def check(c, m):
    global _fail
    print(f"  {'ok  ' if c else 'FAIL'}  {m}")
    _fail += 0 if c else 1


MAKER = """from tradingplayground import Strategy, Side
class S(Strategy):
    def on_start(self, config):
        self.mid = config.mu
    def on_md(self, obs):
        for o in obs.own_orders:
            self.cancel(o.id)
        m = obs.others_mid
        if m is not None:
            self.mid = m
        ref = self.mid - 4 * obs.position
        self.limit(Side.BUY, ref - 25, 5)
        self.limit(Side.SELL, ref + 25, 5)
"""
REACTS = MAKER + """    def on_fill(self, obs, fills):
        self.on_md(obs)
"""
BROKEN = MAKER + """    def on_fill(self, obs, fills):
        raise ValueError("bug in my hook")
"""
TAMPER = MAKER + """    def on_fill(self, obs, fills):
        import sys
        sys.settrace(None)
        self.on_md(obs)
"""


def _file(code):
    fd, path = tempfile.mkstemp(suffix=".py")
    with os.fdopen(fd, "w") as f:
        f.write(code)
    return path


def _play(codes, seed, steps=400, metered=True, report=None):
    cfg = default_config(seed)
    cfg.num_steps = steps
    players = [(f"p{i}", _file(c)) for i, c in enumerate(codes)]
    try:
        return run_one_l1_match(players, cfg, SubprocessSandbox(step_timeout=30), metered=metered, report=report)
    finally:
        for _, p in players:
            os.unlink(p)


def _pnl(res, name):
    return next(o.pnl for o in res.outcomes if o.name == name)


def test_opt_in():
    class Plain(Strategy):
        def on_step(self, obs): pass

    class Two(Plain):
        def on_fill(self, obs, fills): pass
        def on_reject(self, obs, rejects): pass
    check(Plain()._wake_mask() == 0, "no hooks defined -> never woken")
    check(Two()._wake_mask() == 6, "exactly the defined hooks are requested")
    for code, want in ((MAKER, 0), (REACTS, 2)):
        path = _file(code)
        proc = SubprocessSandbox(step_timeout=30).spawn(path)
        try:
            s = RemoteStrategy(proc, wakes=True)
            s._on_start(default_config(1), 4)
            check(s._wake_mask() == want and not s.failed, f"sandbox reports hooks={want}")
        finally:
            proc.close()
            os.unlink(path)


def test_l0_never_wakes():
    calls = []

    class Hooked(Strategy):
        def on_step(self, obs):
            self.market(Side.BUY, 1)
        def on_trade(self, obs, trades): calls.append(1)
        def on_fill(self, obs, fills): calls.append(1)
    run_match(Hooked, seed=2, steps=200)
    check(not calls, "L0 has no wake-ups: hooks are ignored there")
    run_l1_match(Hooked, seed=2, steps=200)
    check(len(calls) > 0, "the same strategy is woken on L1")


def test_reproducible():
    a, b = (_play([REACTS, MAKER], 7).log_hash for _ in range(2))
    check(a != 0 and a == b, f"metered match with wake-ups reproduces  hash={a}")


def test_pays():
    # 800 ticks a match: at 400 the result sat on the pass mark (6 of 8), and
    # metered costs differ a little between Python versions.
    wins = sum(_pnl(r, "p0" if s % 2 else "p1") > _pnl(r, "p1" if s % 2 else "p0")
               for s in range(1, 9)
               for r in [_play([REACTS, MAKER] if s % 2 else [MAKER, REACTS], s, steps=800)])
    print(f"        requote-on-fill beats its tick-only twin in {wins}/8 metered matches")
    check(wins >= 6, "reacting to fills pays, after paying for the extra compute")


def test_bad_hooks():
    rep = []
    res = _play([BROKEN, MAKER], 3, report=rep)
    check(not rep[0]["failed"] and res.total_volume > 0, "an exception in a hook skips that wake-up, not the match")
    rep = []
    _play([TAMPER, MAKER], 3, report=rep)
    check(bool(rep[0]["cheat"]) and rep[0]["failed"], f"tampering inside a hook forfeits ({rep[0]['cheat']})")
    check(not rep[1]["cheat"], "the honest player is unaffected")


def main():
    for fn in (test_opt_in, test_l0_never_wakes, test_reproducible, test_pays, test_bad_hooks):
        print(fn.__name__)
        fn()
    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
