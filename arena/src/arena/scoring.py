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


def league_rating(session, strategy_id, league):
    """Get-or-create the (strategy, league) rating row — tiers are separate
    competitions, so each league carries its own Elo [D-LG2]."""
    r = session.get(Rating, (strategy_id, league))
    if r is None:
        r = Rating(strategy_id=strategy_id, league=league,
                   rating=1000.0, matches_played=0, avg_profit=0.0)
        session.add(r)
    return r


def apply_match(session, group, res, house_bots, league="l0"):
    """Update this league's ratings for the player strategies in `group`."""
    seat_to_strategy = {house_bots + k: st for k, st in enumerate(group)}
    entries = []  # (strategy, rating_row, rank, pnl)
    for o in res.outcomes:
        st = seat_to_strategy.get(o.id)
        if st is not None:
            entries.append((st, league_rating(session, st.id, league), o.rank, o.pnl))

    ranked = [(st.id, r.rating, rank) for (st, r, rank, _) in entries]
    deltas = elo_deltas(ranked)
    for st, r, rank, pnl in entries:
        r.rating += deltas.get(st.id, 0.0)
        r.avg_profit = (r.avg_profit * r.matches_played + pnl) / (r.matches_played + 1)
        r.matches_played += 1
