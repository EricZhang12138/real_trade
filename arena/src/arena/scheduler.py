"""Form and run matches, persist results, update ratings.

A round shuffles the ACTIVE strategies (those the owner chose to compete; seeded)
into matches of K players + the
house bots, runs each on a fresh seed, stores the result + log, and rates it.
In prod a cron/queue drives schedule_round(); in dev it's called directly.
"""
import hashlib
import platform
import random
import secrets

from tradingplayground import L1Config, default_config

from . import l2a, scoring, validation
from .config import (DATA_LEVEL, DATA_LEVELS, DEFAULT_LEAGUE, L1_FEED_NS, L1_HOUSE_COST_NS,
                     L1_TICK_NS, L2A_BOT_CORES, L2A_FENCE, L2A_PLAYERS_PER_MATCH, L2A_TICKS, LEAGUE_KIND, LEAGUES,
                     LOGS_DIR, MATCH_STEPS, NS_PER_C_CALL, NS_PER_OPCODE,
                     PLAYERS_PER_MATCH, RECENT_TRADES_K, STEP_BUDGET_MS,
                     STRATEGIES_DIR)
from .models import ACTIVE, Match, Participant, Strategy
from .sandbox import write_source
from .worker import run_one_l1_match, run_one_match


def strategy_file(st):
    """The file a sandbox runs for this strategy. Written from the stored text
    every time, so what runs is what was just checked (never a file left over
    from an earlier database that happens to have the same name)."""
    p = STRATEGIES_DIR / f"strategy_{st.id}_v{st.version}.py"
    write_source(str(p), st.code)
    return str(p)


def build_match_config(seed, steps=None, league=DEFAULT_LEAGUE):
    """A match's MatchConfig with the arena's season market-rules applied.

    Single place the arena imposes its settings on the engine defaults — add
    future season knobs here.
    """
    cfg = default_config(seed)
    cfg.num_steps = steps or MATCH_STEPS
    cfg.recent_trades_k = RECENT_TRADES_K
    cfg.data_level = DATA_LEVELS.get(league, DATA_LEVEL)   # how much of the book players are shown
    return cfg


def build_l1_config():
    """The l1m league's virtual-time knobs (season settings, one place)."""
    l1 = L1Config()
    l1.tick_interval_ns = L1_TICK_NS
    l1.feed_latency_ns = L1_FEED_NS
    l1.default_compute_latency_ns = L1_HOUSE_COST_NS
    return l1


def match_seed_for(round_seed, idx):
    """The seed of match ``idx`` of a round.

    Whoever has a match's seed can work out its hidden fair price, and a seed is
    shown once its match is over. So the seeds of one round must not follow from
    each other: this is one-way from the round seed (which is never shown).
    """
    h = hashlib.sha256(f"tp-match:{round_seed}:{idx}".encode()).digest()
    return int.from_bytes(h[:8], "big") & ((1 << 62) - 1)


def run_and_store(session, sandbox, group, match_seed, steps, league=DEFAULT_LEAGUE):
    m = Match(seed=match_seed, steps=steps, league=league, status="running")
    session.add(m)
    session.flush()                                   # assign m.id
    log_path = str(LOGS_DIR / f"match_{m.id}.jsonl")

    players = [(f"{st.name} (#{st.id})", strategy_file(st)) for st in group]
    cfg = build_match_config(match_seed, steps, league)
    m.data_level = cfg.data_level                     # results at different levels are not comparable
    house = cfg.num_bots
    report = []                                       # per-player forfeit/cheat verdict

    if league == "l1m":
        # Metered L1: the sandbox host counts each on_md's work and that cost
        # IS the latency. Counts are CPython-version-canonical [D-C2] — record
        # the runtime so the board's unit of account is auditable.
        res = run_one_l1_match(players, cfg, sandbox, l1=build_l1_config(),
                               out_path=log_path, budget_ms=STEP_BUDGET_MS,
                               metered={"ns_per_opcode": NS_PER_OPCODE,
                                        "ns_per_c_call": NS_PER_C_CALL}, report=report)
        m.runtime = "cpython-" + platform.python_version()
    else:
        res = run_one_match(players, cfg, sandbox, out_path=log_path,
                            budget_ms=STEP_BUDGET_MS, report=report)

    m.final_fair = res.final_fair
    m.log_hash = str(res.log_hash)
    m.log_path = log_path
    m.status = "done"

    # report[] is aligned with players[], which is built in `group` order.
    rep_by_sid = {st.id: report[k] for k, st in enumerate(group) if k < len(report)}
    seat_to_strategy = {house + k: st for k, st in enumerate(group)}
    for o in res.outcomes:
        st = seat_to_strategy.get(o.id)
        session.add(Participant(
            match_id=m.id, strategy_id=(st.id if st else None),
            name=(f"{st.name} (#{st.id})" if st else o.name),
            seat=o.id, position=o.position, cash=o.cash, pnl=o.pnl, rank=o.rank,
            maker_volume=o.maker_volume, spread_earned=o.spread_earned,
            cheat=(rep_by_sid.get(st.id, {}).get("cheat", "")[:40] if st else ""),
            errors=(rep_by_sid.get(st.id, {}).get("errors", 0) if st else 0),
            error=(rep_by_sid.get(st.id, {}).get("error", "")[:200] if st else "")))

    scoring.apply_match(session, group, res, house, league=league)
    session.commit()
    return m


def run_l2a_and_store(session, group, idx):
    """One real-time match of C++ bots, played on the L2a machine
    (docs/l2a-league-design.md). Its seed is drawn there: the arena learns it
    with the result. A match that could not be played (a bot that does not
    compile, a machine that does not answer) is stored as failed and rates
    nobody."""
    m = Match(seed=0, steps=L2A_TICKS, league="l2a", status="running", data_level=DATA_LEVELS["l2a"])
    session.add(m)
    session.flush()
    names = [f"{st.name} (#{st.id})" for st in group]
    # Equal bots do not get equal cores, so who sits on which one moves on by
    # one with every match of the round.
    turn = idx % len(L2A_BOT_CORES) if L2A_BOT_CORES else 0
    cores = (L2A_BOT_CORES[turn:] + L2A_BOT_CORES[:turn])[:len(group)]
    try:
        r, log = l2a.run_match(list(zip(names, (st.code for st in group))), m.data_level, cores)
    except Exception as e:                       # the machine could not be reached, or took too long
        r, log = {"ok": False, "error": str(e)}, b""
    if r.get("ok") and L2A_FENCE and not r.get("fenced"):
        r = {"ok": False, "error": "the match was played without the fence"}
    if r.get("ok") and r.get("stream_stalls"):
        # The thread that decides who was first had to wait: the order of
        # arrival cannot be trusted for this match.
        r = {"ok": False, "error": "the engine fell behind, so who was first cannot be trusted"}
    if not r.get("ok"):
        bad = [c["name"] for c in r.get("compile", []) if not c.get("ok")]
        m.status = "failed"
        m.note = (str(r.get("error", "the match could not be trusted")) + (": " + ", ".join(bad) if bad else ""))[:200]
        session.commit()
        return m

    log_path = LOGS_DIR / f"match_{m.id}.jsonl"
    log_path.write_bytes(log)
    res = l2a.as_result(r)
    house = r["house_bots"]
    m.seed = r["seed"]
    m.final_fair = res.final_fair
    m.log_hash = str(res.log_hash)
    m.log_path = str(log_path)
    m.status = "done"
    if not r.get("house_kept_up", True):
        m.note = "the house bots could not send their orders in time: the machine was too busy"
    told = {o["seat"]: o for o in r["outcomes"]}
    for o in res.outcomes:
        st = group[o.id - house] if o.id >= house else None
        session.add(Participant(
            match_id=m.id, strategy_id=(st.id if st else None),
            name=(names[o.id - house] if st else o.name),
            seat=o.id, position=o.position, cash=o.cash, pnl=o.pnl, rank=o.rank,
            maker_volume=o.maker_volume, spread_earned=o.spread_earned,
            error=(l2a.seat_note(told[o.id])[:200] if st else "")))
    scoring.apply_match(session, group, res, house, league="l2a")
    session.commit()
    return m


def schedule_round(session, sandbox, round_seed=None, players_per_match=None, repeats=1, steps=None,
                   league=DEFAULT_LEAGUE):
    """Run one round. Leave ``round_seed`` out for a real round: it is then drawn
    at random, so nobody can know a match's seed ahead of time. Pass one only to
    make a round repeatable (tests, the demo)."""
    if league not in LEAGUES:
        # On Python older than 3.12 that is the metered league: its meter cannot
        # be trusted there (see config.METERED_LEAGUE_OK), so it does not run.
        raise RuntimeError(f"the league {league!r} does not exist on this Python "
                           f"({platform.python_version()}); leagues here: {', '.join(LEAGUES)}")
    if round_seed is None:
        round_seed = secrets.randbits(62)
    players_per_match = players_per_match or (L2A_PLAYERS_PER_MATCH if league == "l2a" else PLAYERS_PER_MATCH)
    steps = steps or MATCH_STEPS
    # A league plays what it was made for: Python strategies, or C++ bots.
    strats = session.query(Strategy).filter_by(status=ACTIVE, kind=LEAGUE_KIND[league]).all()
    if LEAGUE_KIND[league] == "py":
        # Uploads are checked on the way in. This catches code stored before a rule
        # was added: what the arena would refuse today does not compete today.
        strats = [st for st in strats if validation.check_source(st.code)[0]]
    if not strats:
        return []

    rnd = random.Random(round_seed)                   # seeded matchmaking (random seating)
    created, idx = [], 0
    for _ in range(repeats):
        order = strats[:]
        rnd.shuffle(order)
        for i in range(0, len(order), players_per_match):
            group = order[i:i + players_per_match]
            if not group:
                continue
            if league == "l2a":                   # no seed from here: the match draws its own
                created.append(run_l2a_and_store(session, group, idx))
                idx += 1
                continue
            match_seed = match_seed_for(round_seed, idx)
            idx += 1
            created.append(run_and_store(session, sandbox, group, match_seed, steps, league=league))
    return created
