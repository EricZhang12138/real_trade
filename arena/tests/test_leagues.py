"""Arena leagues (docs/arena-leagues-design.md): tiers are separate
competitions — an l1m (metered-L1) round rates only the l1m board, the l0
board is untouched, and the match row records the league + the CPython that
metered it. Run: PYTHONPATH=arena/src python arena/tests/test_leagues.py
"""
import os
import platform
import sys
import tempfile

os.environ["TP_DATA"] = tempfile.mkdtemp(prefix="tp_league_test_")  # before arena.config import
# House bots' declared cost must sit UNAMBIGUOUSLY between the twins' metered
# costs (tight ~ a few us, wasteful ~ hundreds): at the default 1 us the tight
# strategy is on a knife edge with the house refresh and tiny, legitimate
# changes in meter overhead flip the outcome.
os.environ["TP_L1_HOUSE_COST_NS"] = "150000"

from arena import scheduler                        # noqa: E402
from arena.db import get_session, init_db          # noqa: E402
from arena.models import ACTIVE, Match, Rating, Strategy, User  # noqa: E402
from arena.sandbox import SubprocessSandbox        # noqa: E402

_fail = 0
def check(c, m):
    global _fail
    print(f"  {'ok  ' if c else 'FAIL'}  {m}")
    _fail += 0 if c else 1


# A latency-aware event strategy and a wasteful twin: identical decisions, but
# the twin burns opcodes — under metering that is real virtual latency, so the
# tight one should outrank it on the l1m board over enough matches.
TIGHT = """from tradingplayground import Strategy, Side
class S(Strategy):
    def on_md(self, obs):
        ba, bb = obs.best_ask, obs.best_bid
        if ba is not None and ba < obs.signal:
            self.market(Side.BUY, 3)
        elif bb is not None and bb > obs.signal:
            self.market(Side.SELL, 3)
"""
WASTE = """from tradingplayground import Strategy, Side
class S(Strategy):
    def on_md(self, obs):
        n = 0
        for _ in range(30000):
            n += 1
        ba, bb = obs.best_ask, obs.best_bid
        if ba is not None and ba < obs.signal:
            self.market(Side.BUY, 3)
        elif bb is not None and bb > obs.signal:
            self.market(Side.SELL, 3)
"""


def setup():
    init_db()
    s = get_session()
    for i, (name, code) in enumerate([("tight", TIGHT), ("wasteful", WASTE)]):
        u = User(email=f"lg{i}@x.com"); s.add(u); s.flush()
        st = Strategy(owner_id=u.id, name=name, code=code, status=ACTIVE)
        s.add(st); s.flush()
        for lg in ("l0", "l1m"):
            s.add(Rating(strategy_id=st.id, league=lg, rating=1000.0))
    s.commit()
    return s


def main():
    s = setup()
    sb = SubprocessSandbox(step_timeout=30)

    print("test_l1m_round")
    created = scheduler.schedule_round(s, sb, round_seed=11, players_per_match=2,
                                       repeats=1, steps=400, league="l1m")
    check(len(created) == 1, "an l1m round produced a match")
    m = s.get(Match, created[0].id)
    check(m.league == "l1m", f"match is tagged l1m (got {m.league})")
    check(m.runtime == "cpython-" + platform.python_version(),
          f"runtime recorded ({m.runtime}) [D-C2: counts are version-canonical]")
    check(m.log_hash not in ("", "0"), f"match produced a real tape hash ({m.log_hash})")

    print("test_league_isolation")
    l1m_rows = s.query(Rating).filter_by(league="l1m").all()
    l0_rows = s.query(Rating).filter_by(league="l0").all()
    check(all(r.matches_played == 1 for r in l1m_rows), "l1m ratings moved (1 match each)")
    check(all(r.matches_played == 0 for r in l0_rows), "l0 ratings untouched by l1m play")

    created = scheduler.schedule_round(s, sb, round_seed=12, players_per_match=2,
                                       repeats=1, steps=400, league="l0")
    check(len(created) == 1 and created[0].league == "l0", "an l0 round still runs")
    l1m_after = {r.strategy_id: r.matches_played for r in s.query(Rating).filter_by(league="l1m")}
    check(all(v == 1 for v in l1m_after.values()), "l1m ratings untouched by l0 play")

    print("test_metered_edge")
    # More l1m rounds: the tight strategy must come out ahead of its wasteful
    # twin on the l1m board (identical decisions — only metered cost differs).
    for r in range(4):
        scheduler.schedule_round(s, sb, round_seed=20 + r, players_per_match=2,
                                 repeats=1, steps=400, league="l1m")
    by_name = {}
    for st in s.query(Strategy).all():
        r = s.get(Rating, (st.id, "l1m"))
        by_name[st.name] = r.rating
        print(f"        l1m rating {st.name:<9} {r.rating:7.1f}")
    check(by_name["tight"] > by_name["wasteful"],
          "tighter code outranks its wasteful twin on the metered board")

    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
