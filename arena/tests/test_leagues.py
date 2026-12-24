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


# A market maker and a wasteful twin: identical quotes, but the twin burns
# opcodes first — under metering that is real virtual latency (more than a whole
# tick here), so its quotes are always out of date and the tight one should
# outrank it on the l1m board over enough matches.
QUOTE = """        for o in obs.own_orders:
            self.cancel(o.id)
        m = obs.others_mid
        if m is not None:
            self.mid = m
        ref = self.mid - 4 * obs.position
        self.limit(Side.BUY, ref - 25, 5)
        self.limit(Side.SELL, ref + 25, 5)
"""
HEAD = """from tradingplayground import Strategy, Side
class S(Strategy):
    def on_start(self, config):
        self.mid = config.mu
    def on_md(self, obs):
"""
TIGHT = HEAD + QUOTE
WASTE = HEAD + """        n = 0
        for _ in range(30000):
            n += 1
""" + QUOTE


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

    if sys.version_info < (3, 12):
        # Before 3.12 the meter cannot bill work done while an object is cleaned
        # up, so the arena has no metered league there (config.METERED_LEAGUE_OK).
        print("test_no_metered_league_on_old_python")
        from arena.config import LEAGUES
        check(LEAGUES == ("l0",), f"only the unmetered league exists on this Python ({LEAGUES})")
        try:
            scheduler.schedule_round(s, sb, round_seed=11, players_per_match=2, repeats=1,
                                     steps=50, league="l1m")
            refused = False
        except RuntimeError as e:
            refused = "does not exist on this Python" in str(e)
        check(refused, "asking for a metered round is refused, with the reason")
        created = scheduler.schedule_round(s, sb, round_seed=12, players_per_match=2,
                                           repeats=1, steps=200, league="l0")
        check(len(created) == 1 and created[0].league == "l0", "an l0 round still runs")
        print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
        return 1 if _fail else 0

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
