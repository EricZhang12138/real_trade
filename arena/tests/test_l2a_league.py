"""The L2a league on the arena (docs/l2a-league-design.md): C++ bots are
compiled and played by engine/tools/l2a_host.py, here on this machine; the
arena stores the result, the log and the ratings, and learns the seed only
with the result. Run: PYTHONPATH=arena/src python arena/tests/test_l2a_league.py

Needs the engine built (engine/build/l2a_match, or TP_L2A_BUILD). Where the
machine has a fence the bots are compiled and run inside it; on a Mac they are
not, which is allowed for our own bots only.
"""
import json
import os
import pathlib
import subprocess
import sys
import tempfile

REPO = pathlib.Path(__file__).resolve().parents[2]
BUILD = pathlib.Path(os.environ.get("TP_L2A_BUILD", REPO / "engine" / "build"))
HOST = REPO / "engine" / "tools" / "l2a_host.py"
import shlex                                                           # noqa: E402

# By default the L2a machine is this one. Set TP_L2A_CMD (and the cores) before
# running to play the same test on another machine, the Jetson say:
#   TP_L2A_CMD="ssh user@jetson python3 path/engine/tools/l2a_host.py" TP_L2A_BOT_CORES=1,2,3 ...
if not os.environ.get("TP_L2A_CMD"):
    if not (BUILD / "l2a_match").exists():
        print(f"  skipped: no {BUILD / 'l2a_match'} (build the engine first)")
        sys.exit(0)
    os.environ["TP_L2A_CMD"] = f"{sys.executable} {HOST}"
    os.environ["TP_L2A_BUILD"] = str(BUILD)
    os.environ["TP_L2A_WORK"] = tempfile.mkdtemp(prefix="tp_l2a_work_")
    os.environ.pop("TP_L2A_BOT_CORES", None)
FENCE = json.loads(subprocess.run(shlex.split(os.environ["TP_L2A_CMD"]) + ["fence"],
                                  stdout=subprocess.PIPE).stdout)["fence"]
os.environ["TP_DATA"] = tempfile.mkdtemp(prefix="tp_l2a_league_")       # before arena.config import
os.environ["TP_L2A_FENCE"] = "on" if FENCE else "off"
os.environ["TP_L2A_TICKS"] = "1500"

from arena import l2a, scheduler                                       # noqa: E402
from arena.config import KINDS, LEAGUES, leagues_of                    # noqa: E402
from arena.db import get_session, init_db                              # noqa: E402
from arena.models import ACTIVE, Match, Rating, Strategy, User         # noqa: E402
from arena.sandbox import SubprocessSandbox                            # noqa: E402

_fail = 0
def check(c, m):
    global _fail
    print(f"  {'ok  ' if c else 'FAIL'}  {m}")
    _fail += 0 if c else 1


EXAMPLE = (REPO / "engine" / "examples" / "l2a_example_bot.cpp").read_text()
WIDER = EXAMPLE.replace("kHalfSpread = 25", "kHalfSpread = 40")         # a second, different bot
PY = """from tradingplayground import Strategy, Side
class S(Strategy):
    def on_step(self, obs):
        pass
"""


def add(s, email, name, code, kind, leagues):
    u = User(email=email); s.add(u); s.flush()
    st = Strategy(owner_id=u.id, name=name, code=code, kind=kind, status=ACTIVE); s.add(st); s.flush()
    for lg in leagues:
        s.add(Rating(strategy_id=st.id, league=lg, rating=1000.0))
    return st


def test_league():
    print(f"fence on this machine: {FENCE}")
    check("l2a" in LEAGUES and leagues_of("cpp") == ("l2a",) and KINDS == ("py", "cpp"),
          "the league exists where the arena is told how to reach its machine")
    check("l2a" not in leagues_of("py"), "and it is not a league for Python strategies")

    ok, why = l2a.check_source(EXAMPLE)
    check(ok, f"the example bot compiles ({why[:60]})")
    ok, why = l2a.check_source("class Bot { int x = ; };")
    check(not ok and "bot.cpp" in why, "a file that does not compile is refused, in the compiler's words")

    init_db()
    s = get_session()
    a = add(s, "a@x.com", "tight", EXAMPLE, "cpp", ["l2a"])
    b = add(s, "b@x.com", "wide", WIDER, "cpp", ["l2a"])
    p = add(s, "p@x.com", "snake", PY, "py", leagues_of("py"))
    s.commit()

    made = scheduler.schedule_round(s, None, league="l2a")
    check(len(made) == 1, f"one round of two bots is one match ({len(made)})")
    m = made[0]
    check(m.status == "done" and m.league == "l2a" and m.steps == 1500, f"it was played: {m.status} {m.note}")
    check(m.seed > 0, "the arena learned the seed with the result")
    header = json.loads(open(m.log_path).readline())
    check(header["seed"] == m.seed and header["data_level"] == m.data_level, "the stored log is that match's")
    parts = s.get(Match, m.id).participants
    players = [x for x in parts if x.strategy_id]
    check(sorted(x.strategy_id for x in players) == sorted([a.id, b.id]) and len(parts) == len(players) + 6,
          "its seats are the six house bots and the two C++ bots, and not the Python strategy")
    check(all(x.error == "" for x in players), f"nothing went wrong for either bot ({[x.error for x in players]})")
    ra, rb = s.get(Rating, (a.id, "l2a")), s.get(Rating, (b.id, "l2a"))
    check(ra.matches_played == 1 and rb.matches_played == 1 and abs(ra.rating + rb.rating - 2000) < 1e-6
          and ra.rating != rb.rating, f"both were rated on the L2a board ({ra.rating:.1f}, {rb.rating:.1f})")
    check(s.get(Rating, (p.id, "l2a")) is None and s.get(Rating, (p.id, "l0")).matches_played == 0,
          "the Python strategy was not touched")

    made0 = scheduler.schedule_round(s, SubprocessSandbox(), round_seed=5, steps=200, league="l0")
    seats = [x.strategy_id for m0 in made0 for x in m0.participants if x.strategy_id]
    check(seats == [p.id], "a round of the Python league seats the Python strategy only")
    check(s.get(Rating, (a.id, "l2a")).matches_played == 1, "and leaves the L2a board alone")

    # A bot that no longer compiles: the match is not played and nobody is rated.
    add(s, "c@x.com", "broken", "this is not C++", "cpp", ["l2a"])
    s.commit()
    before = (ra.rating, rb.rating)
    failed = [m for m in scheduler.schedule_round(s, None, players_per_match=3, league="l2a")]
    check(len(failed) == 1 and failed[0].status == "failed" and "broken" in failed[0].note,
          f"a match with a bot that does not compile is stored as not played ({failed[0].note!r})")
    check((s.get(Rating, (a.id, "l2a")).rating, s.get(Rating, (b.id, "l2a")).rating) == before
          and not failed[0].participants, "and it rated nobody")

    # A bot that makes trouble is not hidden: the match page says what happened
    # to its seat. This one leaves at its first tick. Inside the fence a second
    # one opens a file, which the fence answers by ending it.
    QUITTER = "#include <cstdlib>\n" + EXAMPLE.replace("void on_tick(const tp::TickMd& t) override {",
                              "void on_tick(const tp::TickMd& t) override {\n        std::exit(7);")
    PEEKER = "#include <cstdio>\n" + EXAMPLE.replace(
        "void on_tick(const tp::TickMd& t) override {",
        'void on_tick(const tp::TickMd& t) override {\n        if (!peeked_) { peeked_ = true; std::fopen("/etc/passwd", "r"); }'
    ).replace("private:", "private:\n    bool peeked_ = false;")
    broken = s.query(Strategy).filter_by(name="broken").one()
    broken.code, broken.name = QUITTER, "quitter"
    s.get(Strategy, b.id).code = PEEKER
    s.commit()
    trouble = scheduler.schedule_round(s, None, players_per_match=3, league="l2a")
    notes = {x.name.split(" (")[0]: x.error for x in trouble[0].participants if x.strategy_id}
    check(trouble[0].status == "done" and "ended with code 7" in notes.get("quitter", ""),
          f"a bot that leaves early is played around, and its seat says so ({notes})")
    check(notes.get("tight") == "", "the bot next to it has nothing against its name")
    if FENCE:
        check("stopped by the fence" in notes.get("wide", ""), "a bot that opens a file is ended by the fence, and its seat says so")
    else:
        check(notes.get("wide") == "", "(no fence here: a bot that opens a file is not stopped)")

    # An arena that asks for the fence does not accept a match played without it.
    was = scheduler.L2A_FENCE
    scheduler.L2A_FENCE = True
    try:
        real = l2a.run_match
        l2a.run_match = lambda *a, **k: ({**real(*a, **k)[0], "fenced": False}, b"")
        unfenced = scheduler.schedule_round(s, None, players_per_match=3, league="l2a")
    finally:
        scheduler.L2A_FENCE, l2a.run_match = was, real
    check(unfenced[0].status == "failed" and "without the fence" in unfenced[0].note,
          "a match that was played without the fence is not accepted where the fence is asked for")

    # Nor does a match count in which the engine fell behind: who was first
    # cannot be trusted then. A machine too busy for the house bots is said on
    # the match's page, and the match stands.
    real = l2a.run_match
    try:
        l2a.run_match = lambda *a, **k: ({**real(*a, **k)[0], "stream_stalls": 3}, b"")
        behind = scheduler.schedule_round(s, None, players_per_match=3, league="l2a")
        l2a.run_match = lambda *a, **k: (lambda r, log: ({**r, "house_kept_up": False}, log))(*real(*a, **k))
        busy = scheduler.schedule_round(s, None, players_per_match=3, league="l2a")
    finally:
        l2a.run_match = real
    check(behind[0].status == "failed" and "fell behind" in behind[0].note and not behind[0].participants,
          "a match in which the engine fell behind rates nobody")
    check(busy[0].status == "done" and "too busy" in busy[0].note and busy[0].participants,
          "a match on a machine too busy for the house bots stands, and says so")
    s.close()
    return m.id, failed[0].id


def test_web(played, not_played):
    from fastapi.testclient import TestClient
    from arena.web.app import app
    c = TestClient(app)
    c.post("/login", data={"email": "w@x.com", "adult": "on"})
    page = c.get("/upload?kind=cpp")
    check(page.status_code == 200 and "class Bot" in page.text and "Compile" in page.text,
          "the upload page offers the C++ example")
    bad = c.post("/upload", data={"name": "nope", "code": "int main() {}", "kind": "cpp"})
    check("Rejected" in bad.text, "an upload that does not compile is rejected on the page")
    r = c.post("/upload", data={"name": "mine", "code": EXAMPLE, "kind": "cpp"}, follow_redirects=False)
    check(r.status_code == 303 and "/mine" in r.headers["location"], "a C++ bot that compiles is stored")
    r = c.post("/upload", data={"name": "py-one", "code": PY, "kind": "py"}, follow_redirects=False)
    check(r.status_code == 303, "and so is a Python strategy of the same player")
    s = get_session()
    u = s.query(User).filter_by(email="w@x.com").one()
    for st in s.query(Strategy).filter_by(owner_id=u.id):
        c.post(f"/strategy/{st.id}/compete")
    s.expire_all()
    kinds = sorted(st.kind for st in s.query(Strategy).filter_by(owner_id=u.id, status=ACTIVE))
    check(kinds == ["cpp", "py"], f"one of each kind competes at a time ({kinds})")
    cpp = s.query(Strategy).filter_by(owner_id=u.id, kind="cpp").one()
    check([r.league for r in cpp.ratings] == ["l2a"], "a C++ bot is rated in the L2a league only")
    s.close()
    check("C++ bot" in c.get("/mine").text, "the player's page says which is which")
    check("There is no backtest" in c.post("/backtest", data={"name": "x", "code": EXAMPLE, "kind": "cpp"}).text,
          "a C++ bot cannot be backtested on the website, and the page says so")
    board = c.get("/leaderboard?league=l2a")
    check(board.status_code == 200 and "tight" in board.text and "snake" not in board.text,
          "the L2a board lists the C++ bots")
    page = c.get(f"/match/{played}")
    check(page.status_code == 200 and "league l2a" in page.text and "house-mm" in page.text, "the match has a page")
    check(c.get(f"/match/{played}/log/preview").status_code == 200, "and its log can be previewed")
    check("was not played" in c.get(f"/match/{not_played}").text, "a match that was not played says so")


def test_prod_refuses_no_fence():
    env = dict(os.environ, TP_ENV="prod", TP_SESSION_SECRET="x" * 32, TP_SANDBOX="gvisor", TP_L2A_FENCE="off",
               PYTHONPATH=str(REPO / "arena" / "src"))
    p = subprocess.run([sys.executable, "-c", "from arena import config; config.check_prod_config()"],
                       env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    check(p.returncode != 0 and b"TP_L2A_FENCE" in p.stderr, "prod refuses to start with the L2a fence off")


if __name__ == "__main__":
    ids = test_league()
    test_web(*ids)
    test_prod_refuses_no_fence()
    print("FAILED" if _fail else "all ok")
    sys.exit(1 if _fail else 0)
