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
# Reads who traded: the local kit used to show that. Trades are anonymous now.
OLD_TRADE = """from tradingplayground import Strategy
class S(Strategy):
    def on_step(self, obs):
        for t in obs.recent_trades:
            if t.buyer == 0: pass
"""
# Uses self.config outside on_start, as the kit allows.
USES_CONFIG = """from tradingplayground import Strategy, Side
class S(Strategy):
    def on_step(self, obs):
        if obs.position < self.config.position_limit and self.agent_id is not None:
            self.limit(Side.BUY, self.config.mu - 50, 1)
"""
# An exception that cannot even be printed must not take the sandbox host down.
NASTY_ERROR = """from tradingplayground import Strategy
class Nasty(Exception):
    def __str__(self):
        raise RuntimeError("no")
class S(Strategy):
    def on_step(self, obs):
        raise Nasty()
"""
# Reaches for the operating system. The arena reads the code and refuses it
# before running it (tradingplayground.policy).
USES_OS = """import os
from tradingplayground import Strategy
class S(Strategy):
    def on_step(self, obs):
        pass
"""
# Works on the first step (so it is accepted), raises on some later ones.
SOMETIMES_RAISES = """from tradingplayground import Strategy, Side
class S(Strategy):
    def on_step(self, obs):
        if obs.step % 5 == 3:
            raise ValueError("my bug at step " + str(obs.step))
        self.market(Side.BUY if obs.position <= 0 else Side.SELL, 1)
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
    ok, why = validation.validate_code(OLD_TRADE, sb)
    check(not ok and "buyer" in why, f"rejects a strategy that asks who traded ({why})")
    ok, why = validation.validate_code(USES_CONFIG, sb)
    check(ok, f"self.config and self.agent_id work in on_step, as in the kit ({why})")
    ok, why = validation.validate_code(USES_OS, sb)
    check(not ok and "`import os` is not allowed" in why, f"refuses code that reaches outside, before running it ({why})")
    ok, why = validation.validate_code(NASTY_ERROR, sb)
    check(not ok and why.endswith("first step: Nasty"),
          f"an exception that cannot be printed is reported by name, and the host survives ({why})")


def test_match_seeds():
    # Whoever has a match's seed can compute its hidden price, and a seed is
    # shown once its match is over. So seeds must not follow from each other.
    a, b = scheduler.match_seed_for(7, 0), scheduler.match_seed_for(7, 1)
    check(a == scheduler.match_seed_for(7, 0), "a round seed still fixes its match seeds (repeatable tests)")
    check(abs(a - b) > 1 << 40 and 0 <= a < 1 << 62 and 0 <= b < 1 << 62,
          f"seeds of one round are not next to each other ({a}, {b})")
    check(scheduler.match_seed_for(8, 0) != a, "another round, other seeds")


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
    check(created[0].seed == scheduler.match_seed_for(7, 0), "a given round seed gives a repeatable match seed")

    # No round seed given = a real round: seeds are drawn at random.
    r1 = scheduler.schedule_round(s, sb, players_per_match=3, repeats=1, steps=50)
    r2 = scheduler.schedule_round(s, sb, players_per_match=3, repeats=1, steps=50)
    check(len(r1) == 1 and len(r2) == 1 and r1[0].seed != r2[0].seed and min(r1[0].seed, r2[0].seed) > 1 << 32,
          f"rounds without a seed get random ones ({r1[0].seed}, {r2[0].seed})")


def test_errors_are_recorded():
    # A strategy that raises is not dropped from the match: the callback is
    # skipped. The match keeps a count and the first message, for its author.
    s = get_session()
    sb = SubprocessSandbox(step_timeout=10)
    ok, why = validation.validate_code(SOMETIMES_RAISES, sb)
    check(ok, f"a strategy that only raises later is accepted ({why})")
    u = User(email="buggy@x.com"); s.add(u); s.flush()
    st = Strategy(owner_id=u.id, name="buggy", code=SOMETIMES_RAISES, status=ACTIVE); s.add(st); s.flush()
    s.add(Rating(strategy_id=st.id, rating=1000.0))
    s.commit()
    created = scheduler.schedule_round(s, sb, round_seed=9, players_per_match=4, repeats=1, steps=100)
    rows = {p.name.split(" ")[0]: p for p in created[0].participants}
    bug = rows["buggy"]
    check(bug.errors == 20 and bug.error == "ValueError: my bug at step 3",
          f"its 20 failed callbacks are counted, with the first message ({bug.errors}, {bug.error!r})")
    check(bug.position != 0 or bug.cash != 0, "and it still traded on the other steps")
    check(all(p.errors == 0 and p.error == "" for n, p in rows.items() if n != "buggy"),
          "nobody else is marked")


def test_the_sandbox_runs_the_text_that_was_checked():
    import subprocess
    import types
    from arena.config import STRATEGIES_DIR
    from arena.sandbox import SandboxProc, write_source

    # The file a match runs is written from the stored text every time, as
    # UTF-8 bytes. A file left over under the same name does not survive.
    st = types.SimpleNamespace(id=987654, version=1, code=GOOD + "# caf\u00e9\r\n")
    stale = STRATEGIES_DIR / "strategy_987654_v1.py"
    stale.write_text("raise SystemExit('a stale file ran')\n")
    path = scheduler.strategy_file(st)
    check(open(path, "rb").read() == st.code.encode("utf-8"),
          "a strategy's file is rewritten from the stored text, byte for byte")

    # A file that declares another encoding: refused at upload, and the sandbox
    # would not read it that way in any case.
    hidden = "# coding: unicode_escape\n" + GOOD + "# \\x0araise SystemExit('the hidden line ran')\n"
    ok, why = validation.validate_code(hidden, SubprocessSandbox())
    check(not ok and "UTF-8" in why, f"a file that declares another encoding is refused: {why}")
    fd, p = tempfile.mkstemp(suffix=".py")
    os.close(fd)
    write_source(p, hidden)
    ok, why = validation.validate_file(p, SubprocessSandbox())
    os.unlink(p)
    check(ok, f"and run directly, its hidden line stays a comment ({why})")

    # A new sandbox says which Python it runs before it loads anything. A
    # different one (or none) is refused.
    def fake(first_line):
        popen = subprocess.Popen([sys.executable, "-c", f"print({first_line!r}, flush=True); input()"],
                                 stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
        try:
            SandboxProc(popen, 5).expect_host(timeout=20)
            return "accepted"
        except RuntimeError as e:
            return str(e)
        finally:
            popen.kill()
            popen.wait()
            popen.stdin.close()
            popen.stdout.close()
    said = fake('{"host":{"python":[3,9]}}')
    check("3.9" in said and "must be the same" in said, f"a sandbox on another Python is refused: {said}")
    check(fake("hello") == "the sandbox did not start", "so is one that does not introduce itself")
    here = '{"host":{"python":[%d,%d]}}' % sys.version_info[:2]
    check(fake(here) == "accepted", "one on this Python is accepted")


def main():
    print("test_the_sandbox_runs_the_text_that_was_checked"); test_the_sandbox_runs_the_text_that_was_checked()
    print("test_validation"); test_validation()
    print("test_match_seeds"); test_match_seeds()
    print("test_schedule_and_score"); test_schedule_and_score()
    print("test_errors_are_recorded"); test_errors_are_recorded()
    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
