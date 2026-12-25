"""Data levels in the arena (docs/data-levels-design.md): how much of the book a
player is shown. 1 = the best bid and ask, 2 = every price, 3 = every order.

What this holds:
  - a sandboxed strategy is shown exactly what an in-process one is, at every
    level, on ticks and on wake-ups (identical log_hash);
  - below level 3 the message to the sandbox is what it always was, and a
    metered strategy is billed more only at level 3. The host code a callback is
    billed for at levels 1 and 2 is pinned;
  - an upload has to work at every level a league plays at, when it is
    uploaded and again when it is put in to compete;
  - a league plays at its own level, each match records it, and a board whose
    matches were played at more than one level says so.

Run: PYTHONPATH=arena/src python arena/tests/test_data_levels.py
"""
import hashlib
import importlib.util
import inspect
import io
import os
import pathlib
import subprocess
import sys
import tempfile
import textwrap
import tokenize

os.environ["TP_DATA"] = tempfile.mkdtemp(prefix="tp_level_test_")   # before arena.config import
os.environ["TP_DATA_LEVEL_L0"] = "3"                                # this arena: l0 shows every order

from tradingplayground import Strategy, default_config, run_l1_match, run_match   # noqa: E402

from arena import config, host, protocol, review, scheduler, validation    # noqa: E402
from arena.db import get_session, init_db                    # noqa: E402
from arena.models import ACTIVE, VALIDATED, Match, Rating, User    # noqa: E402
from arena.models import Strategy as StoredStrategy          # noqa: E402
from arena.sandbox import SubprocessSandbox                  # noqa: E402
from arena.worker import run_one_l1_match, run_one_match     # noqa: E402

HERE = pathlib.Path(__file__).resolve().parent
LEVEL_USER = HERE / "level_strategy.py"

_fail = 0
def check(c, m):
    global _fail
    print(f"  {'ok  ' if c else 'FAIL'}  {m}")
    _fail += 0 if c else 1


def _load(path, name):
    spec = importlib.util.spec_from_file_location("m_" + name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return getattr(mod, name)


def _cfg(seed, steps, level):
    c = default_config(seed)
    c.num_steps = steps
    c.data_level = level
    return c


def test_parity_at_every_level():
    LevelUser = _load(LEVEL_USER, "LevelUser")
    sb = SubprocessSandbox(step_timeout=30)
    for tier in ("L0", "L1"):
        seen = set()
        for level in (1, 2, 3):
            if tier == "L0":
                ih = run_match(LevelUser, seed=21, steps=900, data_level=level).log_hash
                oh = run_one_match([("you", str(LEVEL_USER))], _cfg(21, 900, level), sb).log_hash
            else:
                ih = run_l1_match(LevelUser, seed=21, steps=900, latency_ns=600, data_level=level).log_hash
                oh = run_one_l1_match([("you", str(LEVEL_USER))], _cfg(21, 900, level), sb,
                                      latencies=[600]).log_hash
            check(ih != 0 and ih == oh, f"{tier}, data level {level}: sandboxed == in-process  ({ih})")
            seen.add(ih)
        check(len(seen) == 3, f"{tier}: the strategy really was shown something different at each level")


class _Keys(Strategy):
    """Keeps the message the arena would send its sandbox for a late step."""

    def on_step(self, obs):
        if obs.step == 50:
            self.sent = protocol.obs_to_dict(obs)


def test_message_to_the_sandbox():
    was = ["step", "steps_remaining", "position", "cash", "bids", "asks", "own_orders", "recent_trades"]
    sent = {}
    for level in (1, 2, 3):
        s = _Keys()
        run_match(s, seed=5, steps=60, data_level=level)
        sent[level] = s.sent
    check(list(sent[2]) == was, "data level 2: the message has the fields it always had, in the same order")
    check(list(sent[1]) == was and len(sent[1]["bids"]) == 1 and len(sent[1]["asks"]) == 1,
          "data level 1: the same fields, with one price a side")
    check(sent[1]["bids"] == sent[2]["bids"][:1] and len(sent[2]["bids"]) > 1,
          "and that price is the best one of level 2")
    check(list(sent[3]) == was + ["bid_orders", "ask_orders"], "data level 3: two more fields, the orders")
    check({k: sent[3][k] for k in was} == sent[2], "and the rest is exactly level 2's")
    orders = sent[3]["bid_orders"] + sent[3]["ask_orders"]
    check(orders and all(len(o) == 3 and all(type(x) is int for x in o) for o in orders),
          "an order is [id, px, qty]: three whole numbers and nothing about whose it is")
    # The numbers on orders and trades say nothing else (docs/order-numbers-design.md).
    ids = [o[0] for o in orders]
    check(all(10**9 < i < 2**62 for i in ids) and len(set(ids)) == len(ids),
          f"an order's id is a scrambled number, not a count of orders (e.g. {ids[0]})")
    seqs = [t[0] for t in sent[2]["recent_trades"]]
    check(len(seqs) > 5 and seqs == list(range(seqs[0], seqs[0] + len(seqs))),
          f"a trade's number counts trades and nothing else ({seqs[0]}..{seqs[-1]}, none missing)")


def _cost(sb, path, level, wake=False):
    """What a metered strategy is billed for one callback at a data level: a
    tick, or a wake-up by one of its own fills."""
    proc = sb.spawn(path)
    try:
        proc.send({"type": "start", "rng_seed": 1, "agent_id": 0, "metered": {},
                   "config": {"num_steps": 10, "position_limit": 100, "mu": 10000, "data_level": level}})
        obs = validation._synthetic_obs(level)
        proc.send({"type": "wake", "obs": obs, "trades": [], "rejects": [],
                   "fills": [[obs["own_orders"][0][0], 0, 9980, 1]]}
                  if wake else {"type": "step", "obs": obs})
        return proc.recv().get("cost_ns", -1)
    finally:
        proc.close()


def test_what_the_meter_bills():
    fd, path = tempfile.mkstemp(suffix=".py")
    os.close(fd)
    with open(path, "w", encoding="utf-8") as f:
        f.write("from tradingplayground import Strategy\nclass S(Strategy):\n"
                "    def on_step(self, obs):\n        pass\n    def on_fill(self, obs, fills):\n        pass\n")
    sb = SubprocessSandbox(step_timeout=30)
    tick = {level: _cost(sb, path, level) for level in (1, 2, 3)}
    wake = {level: _cost(sb, path, level, wake=True) for level in (1, 2, 3)}
    os.unlink(path)
    print(f"    a strategy that does nothing, one tick: {tick[1]:,} ns at level 1, "
          f"{tick[2]:,} ns at level 2, {tick[3]:,} ns at level 3; one wake-up: "
          f"{wake[1]:,} / {wake[2]:,} / {wake[3]:,} ns")
    check(0 < tick[1] < tick[2] < tick[3], "the more of the book is built, the more is billed")
    check(0 < wake[1] < wake[2] < wake[3], "on a wake-up as well")


# What a level 1 or 2 callback is billed for before the strategy's own code
# runs. Costs in the metered league move if any of this changes, so it is pinned
# like a golden hash: re-pin on purpose, and say why (data-levels-design.md, D-V9).
BILLED_BELOW_LEVEL_3 = "b2944f632f78cd4e"


def _billed_code():
    """The host code a callback runs around the strategy's own below data level
    3, as one fingerprint. Comments, blank lines and docstrings do not count
    (they cost nothing); every other token does."""
    fns = [host._Obs.__init__, host._OpenOrder.__init__, host._Trade.__init__, host._Fill.__init__,
           host._Reject.__init__, host._step_args, host._wake_args, host._kernel,
           host.Strategy._begin, host.Strategy._run_step, host.Strategy._run_wake]
    words = []
    for fn in fns:
        toks = [t for t in tokenize.generate_tokens(io.StringIO(textwrap.dedent(inspect.getsource(fn))).readline)
                if t.type not in (tokenize.COMMENT, tokenize.NL)]
        for i, t in enumerate(toks):
            if t.type == tokenize.INDENT:
                words.append("<in>")
            elif t.type == tokenize.DEDENT:
                words.append("<out>")
            elif t.type == tokenize.STRING:
                alone = toks[i - 1].type in (tokenize.INDENT, tokenize.NEWLINE) and toks[i + 1].type == tokenize.NEWLINE
                if not alone:                               # a string on a line of its own is a docstring
                    words.append(t.string)
            elif t.type in (tokenize.NAME, tokenize.OP, tokenize.NUMBER):
                words.append(t.string)
            elif t.type not in (tokenize.NEWLINE, tokenize.ENDMARKER):
                words.append(f"<{tokenize.tok_name[t.type]}>")   # anything new (an f-string, say) changes the print
    return hashlib.sha256(" ".join(words).encode()).hexdigest()[:16]


def test_level_2_is_billed_what_it_was():
    got = _billed_code()
    check(got == BILLED_BELOW_LEVEL_3,
          f"the host code a level 1 or 2 callback is billed for is the pinned one ({got})")
    # The order lists must not be built, or even set, on that path: they are
    # class attributes of the level 2 observation, and a class of their own at level 3.
    obs = host._Obs(validation._synthetic_obs(2))
    check("bid_orders" not in vars(obs) and obs.bid_orders is None and obs.ask_orders is None,
          "below level 3 an observation carries no order list of its own")
    three = host._ObsOrders(validation._synthetic_obs(3))
    mine, bid, ask = validation._OWN_ID, validation._BID_ID, validation._ASK_ID
    check(type(three.bid_orders) is tuple and three.bid_orders == ((bid, 9990, 5), (mine, 9980, 5))
          and three.ask_orders == ((ask, 10010, 5),), "at level 3 they are tuples of (id, px, qty)")


ALL_LEVELS = """from tradingplayground import Strategy, Side
class S(Strategy):
    def on_step(self, obs):
        if obs.best_bid is not None:
            self.limit(Side.BUY, obs.best_bid, 1)
"""
NEEDS_ORDERS = """from tradingplayground import Strategy
class S(Strategy):
    def on_step(self, obs):
        self.n = sum(qty for oid, px, qty in obs.bid_orders)
"""
NEEDS_DEPTH = """from tradingplayground import Strategy
class S(Strategy):
    def on_step(self, obs):
        self.second = obs.bids[1]
"""
BREAKS_ON_ORDERS = """from tradingplayground import Strategy
class S(Strategy):
    def on_step(self, obs):
        self.n = 1 // (obs.bid_orders is None)
"""
ID_AS_A_SMALL_NUMBER = """from tradingplayground import Strategy
class S(Strategy):
    def on_start(self, config):
        self.note = [None] * 100000          # room for every order of a match, if ids were 1, 2, 3, ...
    def on_step(self, obs):
        for o in obs.own_orders:
            self.note[o.id] = obs.step
"""


def _validate(code, levels):
    fd, path = tempfile.mkstemp(suffix=".py")
    os.close(fd)
    with open(path, "w", encoding="utf-8") as f:
        f.write(code)
    try:
        return validation.validate_file(path, SubprocessSandbox(step_timeout=30), levels=levels)
    finally:
        os.unlink(path)


def test_upload_must_work_at_every_level_played():
    ok, why = _validate(ALL_LEVELS, [1, 2, 3])
    check(ok, f"a strategy that reads only the top of the book is accepted at every level ({why})")
    ok, why = _validate(NEEDS_ORDERS, [3])
    check(ok, f"one that needs the orders is accepted where every league shows them ({why})")
    ok, why = _validate(NEEDS_ORDERS, [2])
    check(not ok and "NoneType" in why, f"and refused where a league shows prices only: {why}")
    ok, why = _validate(NEEDS_ORDERS, [2, 3])
    check(not ok and "at data level 2" in why, f"with leagues at different levels it says which one: {why}")
    ok, why = _validate(NEEDS_DEPTH, [1, 2])
    check(not ok and "at data level 1" in why, f"one that needs a second price is refused at level 1: {why}")
    ok, why = _validate(BREAKS_ON_ORDERS, [1, 2, 3])
    check(not ok and "at data level 3" in why, f"every level is tried, not only the first: {why}")
    ok, why = validation.validate_code(NEEDS_DEPTH, SubprocessSandbox(step_timeout=30))
    check(ok, "left alone, an upload is checked at the levels this arena's leagues play at "
              f"({sorted(set(config.DATA_LEVELS.values()))})")
    ok, why = validation.validate_code(BREAKS_ON_ORDERS, SubprocessSandbox(step_timeout=30))
    check(not ok and "ZeroDivisionError" in why,
          f"so one that breaks where a league shows the orders (l0 here) is refused: {why}")


def test_upload_check_shows_ids_as_a_match_does():
    # Found by the review of the order-number fix: the made-up observation still
    # had the ids 1, 2, 3, so a strategy that used an id as a list index was
    # accepted and then raised on nearly every step of every match.
    three = validation._synthetic_obs(3)
    ids = [o[0] for o in three["own_orders"] + three["bid_orders"] + three["ask_orders"]]
    check(all(10**9 < i < 2**62 for i in ids),
          f"the ids in the upload check's observation are large, as a match's are (e.g. {ids[0]})")
    check(three["own_orders"][0][0] in [o[0] for o in three["bid_orders"]],
          "and the strategy's own order is in the list of every order under its id")
    for level in (1, 2, 3):
        ok, why = _validate(ID_AS_A_SMALL_NUMBER, [level])
        check(not ok and "IndexError" in why,
              f"level {level}: a strategy that takes an id for a small number is refused at upload: {why}")


def test_a_league_plays_at_its_level():
    check(config.DATA_LEVELS["l0"] == 3, "TP_DATA_LEVEL_L0 sets the level of that league")
    if "l1m" in config.DATA_LEVELS:
        check(config.DATA_LEVELS["l1m"] == 2, "and leaves the others at the default, 2")
    check(scheduler.build_match_config(1, 10, "l0").data_level == 3, "a match is built at its league's level")
    check(scheduler.build_match_config(1, 10, "no-such-league").data_level == 2, "an unknown league gets the default")
    os.environ["TP_TEST_LEVEL"] = "4"
    try:
        config._data_level("TP_TEST_LEVEL", 2)
        check(False, "a level that is not 1, 2 or 3 is refused")
    except RuntimeError as e:
        check("1, 2 or 3" in str(e), f"a level that is not 1, 2 or 3 is refused: {e}")
    os.environ["TP_TEST_LEVEL"] = ""
    check(config._data_level("TP_TEST_LEVEL", 2) == 2, "an empty setting means the default")
    names = ["TP_DATA", "TP_DATA_LEVEL", "TP_DATA_LEVEL_L0", "TP_DATA_LEVEL_L1M", "TP_DATA_LEVEL_L1", "TP_DATA_LEVEL_l0"]
    check(config._unknown_level_settings(names) == ["TP_DATA_LEVEL_L1", "TP_DATA_LEVEL_l0"],
          "a level set for a league that does not exist is caught, not ignored")

    def starts(**settings):
        """Does an arena with these settings get as far as reading its configuration?"""
        env = {k: v for k, v in os.environ.items() if not k.startswith("TP_DATA_LEVEL")}
        env.update(settings, TP_DATA=tempfile.mkdtemp(prefix="tp_level_cfg_"))
        r = subprocess.run([sys.executable, "-c", "import arena.config"], env=env, capture_output=True, text=True)
        return r.returncode == 0, (r.stderr.strip().splitlines() or [""])[-1]

    check(starts(TP_DATA_LEVEL="3", TP_DATA_LEVEL_L0="1")[0], "an arena with good level settings starts")
    ok, why = starts(TP_DATA_LEVEL_L1="3")
    check(not ok and "no such league" in why, f"one with a level for a league that does not exist refuses to start: {why}")
    ok, why = starts(TP_DATA_LEVEL="5")
    check(not ok and "1, 2 or 3" in why, f"and so does one with a level that does not exist: {why}")

    init_db()
    s = get_session()
    code = open(LEVEL_USER, encoding="utf-8").read()
    for i in range(2):
        u = User(email=f"lvl{i}@x.com")
        s.add(u)
        s.flush()
        st = StoredStrategy(owner_id=u.id, name=f"level-{i}", code=code, status=ACTIVE)
        s.add(st)
        s.flush()
        for lg in config.LEAGUES:
            s.add(Rating(strategy_id=st.id, league=lg, rating=1000.0))
    s.commit()
    sb = SubprocessSandbox(step_timeout=30)
    for lg in config.LEAGUES:
        made = scheduler.schedule_round(s, sb, round_seed=9, players_per_match=2, steps=300, league=lg)
        check(len(made) == 1 and made[0].status == "done", f"{lg}: a round runs")
    for m in s.query(Match).all():
        check(m.data_level == config.DATA_LEVELS[m.league],
              f"match #{m.id} ({m.league}) records the level it ran at: {m.data_level}")
        played_at = review.load_log(m.log_path)[0].get("data_level")
        check(played_at == m.data_level, f"match #{m.id}: and its log says it was played at that level ({played_at})")
        errs = [(p.name, p.errors, p.error) for p in m.participants if p.errors or p.cheat]
        check(not errs, f"match #{m.id}: no strategy raised or was forfeited {errs}")

    from fastapi.testclient import TestClient
    from arena.web.app import app
    c = TestClient(app)
    board = c.get("/leaderboard?league=l0").text
    check("Data level 3" in board, "the l0 board says it is at data level 3")
    check("were played at data level" not in board, "and nothing more, while every match behind it was played there")
    if "l1m" in config.LEAGUES:
        check("Data level 2" in c.get("/leaderboard?league=l1m").text, "the l1m board says it is at data level 2")
    one = s.query(Match).filter_by(league="l0").first()
    check("data level 3" in c.get(f"/match/{one.id}").text, "a match page says which level it ran at")

    # A league whose level was changed: its board holds matches from before.
    s.add(Match(seed=1, steps=1, league="l0", status="done", data_level=1))
    s.commit()
    check("were played at data level 1" in c.get("/leaderboard?league=l0").text,
          "a board with matches from another level says so")

    # Put in to compete, a strategy is tried again at the levels played today.
    c.post("/login", data={"email": "lvl0@x.com", "adult": "on"})
    owner = s.query(User).filter_by(email="lvl0@x.com").one()
    stale = StoredStrategy(owner_id=owner.id, name="from-another-season", code=BREAKS_ON_ORDERS, status=VALIDATED)
    fine = StoredStrategy(owner_id=owner.id, name="still-fine", code=ALL_LEVELS, status=VALIDATED)
    s.add_all([stale, fine])
    s.commit()
    r = c.post(f"/strategy/{stale.id}/compete", follow_redirects=False)
    s.refresh(stale)
    check(stale.status == VALIDATED and "cannot+compete" in r.headers.get("location", ""),
          f"one that no longer works at a league's level does not start competing: {r.headers.get('location', '')[:110]}")
    c.post(f"/strategy/{fine.id}/compete", follow_redirects=False)
    s.refresh(fine)
    check(fine.status == ACTIVE, "one that works does")


def main():
    for t in (test_parity_at_every_level, test_message_to_the_sandbox, test_what_the_meter_bills,
              test_level_2_is_billed_what_it_was,
              test_upload_must_work_at_every_level_played, test_upload_check_shows_ids_as_a_match_does,
              test_a_league_plays_at_its_level):
        print(t.__name__)
        t()
    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
