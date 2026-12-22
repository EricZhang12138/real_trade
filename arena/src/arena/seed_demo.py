"""End-to-end demo with no web: create users, upload + validate strategies, run
scheduling rounds, print the leaderboard. Run:
    PYTHONPATH=arena/src python -m arena.seed_demo
"""
from . import scheduler, validation
from .config import LEAGUES, SANDBOX_BACKEND
from .db import get_session, init_db
from .models import ACTIVE, RETIRED, Rating, Strategy, User
from .sandbox import get_sandbox

MAKER = """from tradingplayground import Strategy, Side
class S(Strategy):
    HS = {hs}
    SKEW = {skew}
    def on_step(self, obs):
        for o in obs.own_orders:
            self.cancel(o.id)
        ref = obs.signal - self.SKEW * obs.position
        self.limit(Side.BUY,  ref - self.HS, 5)
        self.limit(Side.SELL, ref + self.HS, 5)
"""

TAKER = """from tradingplayground import Strategy, Side
class S(Strategy):
    def on_step(self, obs):
        if obs.best_ask is not None and obs.signal > obs.best_ask + 25:
            self.market(Side.BUY, 5)
        elif obs.best_bid is not None and obs.signal < obs.best_bid - 25:
            self.market(Side.SELL, 5)
"""

NOTHING = """from tradingplayground import Strategy
class S(Strategy):
    def on_step(self, obs):
        pass
"""

ENTRANTS = [
    ("alice@example.com", "maker-wide", MAKER.format(hs=45, skew=4)),
    ("bob@example.com",   "maker-mid",  MAKER.format(hs=30, skew=3)),
    ("carol@example.com", "taker",      TAKER),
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
    for lg in LEAGUES:   # one rating per league — tiers never share a board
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
    created = scheduler.schedule_round(session, sandbox, round_seed=200,
                                       players_per_match=2, repeats=1, steps=600,
                                       league="l1m")
    print(f"  ran {len(created)} l1m (metered) matches")

    for lg in LEAGUES:
        print(f"\nLeaderboard [{lg}]:")
        print(f"  {'rank':<4} {'strategy':<14} {'rating':>7} {'played':>7} {'avg profit':>12}")
        rows = (session.query(Strategy, Rating)
                .join(Rating, (Rating.strategy_id == Strategy.id) & (Rating.league == lg))
                .order_by(Rating.rating.desc()).all())
        for i, (st, rat) in enumerate(rows, 1):
            print(f"  {i:<4} {st.name:<14} {rat.rating:>7.0f} {rat.matches_played:>7} {rat.avg_profit:>12.0f}")


if __name__ == "__main__":
    main()
