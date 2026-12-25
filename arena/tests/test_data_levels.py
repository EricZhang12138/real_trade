"""Data levels in the arena (docs/data-levels-design.md): how much of the book a
player is shown. 1 = the best bid and ask, 2 = every price, 3 = every order.

What this holds:
  - a sandboxed strategy is shown exactly what an in-process one is, at every
    level, on ticks and on wake-ups (identical log_hash);
  - below level 3 the message to the sandbox is what it always was, and a
    metered strategy is billed more only at level 3;
  - an upload has to work at every level a league plays at;
  - a league plays at its own level, and each match records it.

Run: PYTHONPATH=arena/src python arena/tests/test_data_levels.py
"""
import importlib.util
import os
import pathlib
import sys
import tempfile

os.environ["TP_DATA"] = tempfile.mkdtemp(prefix="tp_level_test_")   # before arena.config import
os.environ["TP_DATA_LEVEL_L0"] = "3"                                # this arena: l0 shows every order

from tradingplayground import Strategy, default_config, run_l1_match, run_match   # noqa: E402

from arena import config, protocol, scheduler, validation    # noqa: E402
from arena.db import get_session, init_db                    # noqa: E402
from arena.models import ACTIVE, Match, Rating, User         # noqa: E402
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


def _cost(sb, path, level):
    """What a metered strategy is billed for one callback at a data level."""
    proc = sb.spawn(path)
    try:
        proc.send({"type": "start", "rng_seed": 1, "agent_id": 0, "metered": {},
                   "config": {"num_steps": 10, "position_limit": 100, "mu": 10000, "data_level": level}})
        proc.send({"type": "step", "obs": validation._synthetic_obs(level)})
        return proc.recv().get("cost_ns", -1)
    finally:
        proc.close()


def test_what_the_meter_bills():
    fd, path = tempfile.mkstemp(suffix=".py")
    os.close(fd)
    with open(path, "w", encoding="utf-8") as f:
        f.write("from tradingplayground import Strategy\nclass S(Strategy):\n    def on_step(self, obs):\n        pass\n")
    sb = SubprocessSandbox(step_timeout=30)
    cost = {level: _cost(sb, path, level) for level in (1, 2, 3)}
    os.unlink(path)
    print(f"    a strategy that does nothing, one callback: {cost[1]:,} ns at level 1, "
          f"{cost[2]:,} ns at level 2, {cost[3]:,} ns at level 3")
    check(0 < cost[1] < cost[2] < cost[3], "the more of the book is built, the more is billed")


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
        errs = [(p.name, p.errors, p.error) for p in m.participants if p.errors or p.cheat]
        check(not errs, f"match #{m.id}: no strategy raised or was forfeited {errs}")

    from fastapi.testclient import TestClient
    from arena.web.app import app
    c = TestClient(app)
    check("Data level 3" in c.get("/leaderboard?league=l0").text, "the l0 board says it is at data level 3")
    if "l1m" in config.LEAGUES:
        check("Data level 2" in c.get("/leaderboard?league=l1m").text, "the l1m board says it is at data level 2")
    one = s.query(Match).filter_by(league="l0").first()
    check("data level 3" in c.get(f"/match/{one.id}").text, "a match page says which level it ran at")


def main():
    for t in (test_parity_at_every_level, test_message_to_the_sandbox, test_what_the_meter_bills,
              test_upload_must_work_at_every_level_played, test_a_league_plays_at_its_level):
        print(t.__name__)
        t()
    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
