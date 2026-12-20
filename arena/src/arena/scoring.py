"""Rating from finishing position — multiplayer Elo (pairwise within a match)."""
from .models import Rating


def _expected(ra, rb):
    return 1.0 / (1.0 + 10 ** ((rb - ra) / 400.0))


def elo_deltas(ranked, k=24):
    """ranked: [(id, rating, rank)] (rank 1 = best). Returns {id: delta}."""
    n = len(ranked)
    deltas = {eid: 0.0 for eid, _, _ in ranked}
    if n < 2:
        return deltas
    for ei, ri, ki in ranked:
        acc = 0.0
        for ej, rj, kj in ranked:
            if ei == ej:
                continue
            s = 1.0 if ki < kj else (0.0 if ki > kj else 0.5)
            acc += s - _expected(ri, rj)
        deltas[ei] = k * acc / (n - 1)
    return deltas


def apply_match(session, group, res, house_bots):
    """Update ratings for the player strategies in `group` from a MatchResult."""
    seat_to_strategy = {house_bots + k: st for k, st in enumerate(group)}
    entries = []  # (strategy, rank, pnl)
    for o in res.outcomes:
        st = seat_to_strategy.get(o.id)
        if st is not None:
            entries.append((st, o.rank, o.pnl))

    for st, _, _ in entries:            # ensure a Rating row exists
        if st.rating is None:
            st.rating = Rating(strategy_id=st.id, rating=1000.0, matches_played=0, avg_profit=0.0)
            session.add(st.rating)

    ranked = [(st.id, st.rating.rating, rank) for (st, rank, _) in entries]
    deltas = elo_deltas(ranked)
    for st, rank, pnl in entries:
        r = st.rating
        r.rating += deltas.get(st.id, 0.0)
        r.avg_profit = (r.avg_profit * r.matches_played + pnl) / (r.matches_played + 1)
        r.matches_played += 1
