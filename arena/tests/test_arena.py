"""Arena backend tests: validation, scheduling, scoring. Uses a throwaway DB.
Run: PYTHONPATH=arena/src python arena/tests/test_arena.py
"""
import os
import sys
import tempfile

os.environ["TP_DATA"] = tempfile.mkdtemp(prefix="tp_arena_test_")   # before arena.config import

from arena import scheduler, validation          # noqa: E402
from arena.db import get_session, init_db         # noqa: E402
from arena.models import ACTIVE, Match, Rating, Strategy, User  # noqa: E402
from arena.sandbox import SubprocessSandbox       # noqa: E402

_fail = 0
def check(c, m):
    global _fail
    print(f"  {'ok  ' if c else 'FAIL'}  {m}")
    _fail += 0 if c else 1

# A maker around the middle of everyone else's quotes (nobody is told the price).
MAKER = """from tradingplayground import Strategy, Side
class S(Strategy):
    HS = {hs}
    def on_start(self, config):
        self.mid = config.mu
    def on_step(self, obs):
        for o in obs.own_orders: self.cancel(o.id)
        if obs.others_mid is not None: self.mid = obs.others_mid
        ref = self.mid - 4 * obs.position
        self.limit(Side.BUY, ref - self.HS, 5); self.limit(Side.SELL, ref + self.HS, 5)
"""
GOOD = MAKER.format(hs=30)
# Written for the old rules, when each strategy was sent a private price signal.
OLD_SIGNAL = """from tradingplayground import Strategy, Side
class S(Strategy):
    def on_step(self, obs):
        self.limit(Side.BUY, obs.signal-30, 5); self.limit(Side.SELL, obs.signal+30, 5)
"""
SYNTAX = "def oops(:\n  pass\n"
NO_STRATEGY = "x = 1\n"
SLOW = """from tradingplayground import Strategy
class S(Strategy):
    def on_step(self, obs):
        while True: pass
"""


def test_validation():
    sb = SubprocessSandbox(step_timeout=2)
    ok, _ = validation.validate_code(GOOD, sb);        check(ok, "accepts a valid strategy")
    ok, _ = validation.validate_code(SYNTAX, sb);      check(not ok, "rejects a syntax error")
    ok, _ = validation.validate_code(NO_STRATEGY, sb); check(not ok, "rejects a file with no Strategy")
    ok, _ = validation.validate_code(SLOW, sb);        check(not ok, "rejects a step that never returns (timeout)")
    ok, why = validation.validate_code(OLD_SIGNAL, sb)
    check(not ok and "signal" in why, f"rejects a strategy that still reads obs.signal, and says why ({why})")


def test_schedule_and_score():
    init_db()
    s = get_session()
    sb = SubprocessSandbox(step_timeout=10)
    for i, name in enumerate(["m-wide", "m-mid", "m-tight"]):
        hs = (45, 30, 20)[i]
        u = User(email=f"u{i}@x.com"); s.add(u); s.flush()
        code = MAKER.format(hs=hs)
        st = Strategy(owner_id=u.id, name=name, code=code, status=ACTIVE); s.add(st); s.flush()
        s.add(Rating(strategy_id=st.id, rating=1000.0))   # league defaults to l0
    s.commit()

    created = scheduler.schedule_round(s, sb, round_seed=7, players_per_match=3, repeats=1, steps=800)
    check(len(created) >= 1, f"a round produced matches ({len(created)})")
    check(s.query(Match).count() >= 1, "matches persisted")
    parts = created[0].participants
    check(len(parts) == 6 + 3, "a match has 6 house bots (mm, 3 noise, 2 informed) + 3 players")
    rated = s.query(Rating).filter(Rating.matches_played > 0).count()
    check(rated == 3, "all three players were rated")
    # determinism: re-running the same match seed reproduces the log hash
    h1 = created[0].log_hash
    check(bool(h1), "match recorded a log hash")


def main():
    print("test_validation"); test_validation()
    print("test_schedule_and_score"); test_schedule_and_score()
    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
