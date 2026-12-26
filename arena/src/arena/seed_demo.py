"""End-to-end demo with no web: create users, upload + validate strategies, run
scheduling rounds, print the leaderboard. Run:
    PYTHONPATH=arena/src python -m arena.seed_demo
"""
from . import scheduler, validation
from .config import LEAGUES, SANDBOX_BACKEND, leagues_of
from .db import get_session, init_db
from .models import ACTIVE, RETIRED, Rating, Strategy, User
from .sandbox import get_sandbox

# Nobody is told the price. A maker quotes around the middle of everyone else's
# quotes; the follower buys when buyers have been crossing and sells when
# sellers have (it pays the spread each time, so expect it near the bottom).
MAKER = """from tradingplayground import Strategy, Side
class S(Strategy):
    HS = {hs}
    SKEW = {skew}
    def on_start(self, config):
        self.mid = config.mu
    def on_step(self, obs):
        for o in obs.own_orders:
            self.cancel(o.id)
        if obs.others_mid is not None:
            self.mid = obs.others_mid
        ref = self.mid - self.SKEW * obs.position
        self.limit(Side.BUY,  ref - self.HS, 5)
        self.limit(Side.SELL, ref + self.HS, 5)
"""

FOLLOWER = """from tradingplayground import Strategy, Side
class S(Strategy):
    def on_start(self, config):
        self.seen = 0
    def on_step(self, obs):
        flow = 0
        for t in obs.recent_trades:
            if t.seq > self.seen:
                self.seen = t.seq
                flow += t.qty if t.aggressor == Side.BUY else -t.qty
        if flow >= 8 and obs.position < 20:
            self.market(Side.BUY, 3)
        elif flow <= -8 and obs.position > -20:
            self.market(Side.SELL, 3)
"""

NOTHING = """from tradingplayground import Strategy
class S(Strategy):
    def on_step(self, obs):
        pass
"""

ENTRANTS = [
    ("alice@example.com", "maker-wide", MAKER.format(hs=45, skew=4)),
    ("bob@example.com",   "maker-mid",  MAKER.format(hs=25, skew=4)),
    ("carol@example.com", "follower",   FOLLOWER),
    ("dave@example.com",  "do-nothing", NOTHING),
]


def upload(session, email, name, code, sandbox):
    ok, msg = validation.validate_code(code, sandbox)
    print(f"  validate {name:<12} -> {'OK' if ok else 'REJECT'} ({msg})")
    if not ok:
        return None
    user = session.query(User).filter_by(email=email).first()
    if not user:
        user = User(email=email)
        session.add(user)
        session.flush()
    # Demo seeds strategies straight into competition (skips the manual promote step).
    for s in session.query(Strategy).filter_by(owner_id=user.id, status=ACTIVE):
        s.status = RETIRED                      # one active strategy per player
    st = Strategy(owner_id=user.id, name=name, code=code, version=1, status=ACTIVE)
    session.add(st)
    session.flush()
    for lg in leagues_of("py"):   # one rating per league — tiers never share a board
        session.add(Rating(strategy_id=st.id, league=lg, rating=1000.0))
    session.commit()
    return st


def main():
    init_db()
    session = get_session()
    sandbox = get_sandbox(SANDBOX_BACKEND)

    print("Uploading + validating entrants:")
    for email, name, code in ENTRANTS:
        upload(session, email, name, code, sandbox)

    print("\nRunning scheduling rounds...")
    total = 0
    for r in range(3):
        created = scheduler.schedule_round(session, sandbox, round_seed=100 + r,
                                           players_per_match=2, repeats=2, steps=1500)
        total += len(created)
    print(f"  ran {total} l0 matches")
    if "l1m" in LEAGUES:
        created = scheduler.schedule_round(session, sandbox, round_seed=200,
                                           players_per_match=2, repeats=1, steps=600,
                                           league="l1m")
        print(f"  ran {len(created)} l1m (metered) matches")
    else:
        print("  no l1m (metered) league on this Python: it needs 3.12 or newer")

    for lg in leagues_of("py"):
        print(f"\nLeaderboard [{lg}]:")
        print(f"  {'rank':<4} {'strategy':<14} {'rating':>7} {'played':>7} {'avg profit':>12}")
        rows = (session.query(Strategy, Rating)
                .join(Rating, (Rating.strategy_id == Strategy.id) & (Rating.league == lg))
                .order_by(Rating.rating.desc()).all())
        for i, (st, rat) in enumerate(rows, 1):
            print(f"  {i:<4} {st.name:<14} {rat.rating:>7.0f} {rat.matches_played:>7} {rat.avg_profit:>12.0f}")


if __name__ == "__main__":
    main()
