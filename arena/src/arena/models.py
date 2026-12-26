"""Arena data model."""
from datetime import datetime, timezone

from sqlalchemy import (BigInteger, DateTime, Float, ForeignKey, Integer,
                        String, Text)
from sqlalchemy.orm import Mapped, mapped_column, relationship

from .db import Base


def _now():
    return datetime.now(timezone.utc)


# Strategy lifecycle. Validation is a technical gate (does the code run safely);
# ACTIVE is an intent gate the owner sets ("compete with this one"). The scheduler
# and leaderboard only ever look at ACTIVE.
DRAFT = "draft"          # uploaded, not yet validated (reserved for async validation)
VALIDATED = "validated"  # passed the sandbox check, ready but not competing
ACTIVE = "active"        # the owner's chosen competing strategy — scheduler pulls these
RETIRED = "retired"      # was active, replaced by a newer pick (kept for history)


class User(Base):
    __tablename__ = "users"
    id: Mapped[int] = mapped_column(primary_key=True)
    email: Mapped[str] = mapped_column(String(255), unique=True)
    created: Mapped[datetime] = mapped_column(DateTime(timezone=True), default=_now)
    strategies: Mapped[list["Strategy"]] = relationship(back_populates="owner")


class Strategy(Base):
    __tablename__ = "strategies"
    id: Mapped[int] = mapped_column(primary_key=True)
    owner_id: Mapped[int] = mapped_column(ForeignKey("users.id"))
    name: Mapped[str] = mapped_column(String(100))
    code: Mapped[str] = mapped_column(Text)
    # What `code` is: "py", a Python strategy for the leagues the arena runs
    # itself, or "cpp", the C++ source of a bot for the L2a league.
    kind: Mapped[str] = mapped_column(String(8), default="py")
    version: Mapped[int] = mapped_column(Integer, default=1)
    status: Mapped[str] = mapped_column(String(20), default=VALIDATED)
    created: Mapped[datetime] = mapped_column(DateTime(timezone=True), default=_now)
    owner: Mapped["User"] = relationship(back_populates="strategies")
    ratings: Mapped[list["Rating"]] = relationship(back_populates="strategy")


class Rating(Base):
    """Per-(strategy, league) rating — tiers are separate competitions, so a
    strategy carries one row per league (docs/arena-leagues-design.md D-LG2)."""
    __tablename__ = "ratings"
    strategy_id: Mapped[int] = mapped_column(ForeignKey("strategies.id"), primary_key=True)
    league: Mapped[str] = mapped_column(String(8), primary_key=True, default="l0")
    rating: Mapped[float] = mapped_column(Float, default=1000.0)
    matches_played: Mapped[int] = mapped_column(Integer, default=0)
    avg_profit: Mapped[float] = mapped_column(Float, default=0.0)
    strategy: Mapped["Strategy"] = relationship(back_populates="ratings")


class Match(Base):
    __tablename__ = "matches"
    id: Mapped[int] = mapped_column(primary_key=True)
    seed: Mapped[int] = mapped_column(BigInteger)
    steps: Mapped[int] = mapped_column(Integer)
    league: Mapped[str] = mapped_column(String(8), default="l0")
    # The CPython that metered the match (l1m) — metered costs are version-
    # canonical [D-C2], so the board's unit of account is pinned and auditable.
    runtime: Mapped[str] = mapped_column(String(40), default="")
    # How much of the book the players were shown: 1 best bid and ask, 2 every
    # price, 3 every order (docs/data-levels-design.md). 2 for every match from
    # before this column existed, which is what they ran at.
    data_level: Mapped[int] = mapped_column(Integer, default=2)
    status: Mapped[str] = mapped_column(String(20), default="done")
    # Why a match has no result, when it has none ("failed"): an L2a match
    # whose bot did not compile, or whose machine could not be reached.
    note: Mapped[str] = mapped_column(String(200), default="")
    final_fair: Mapped[int] = mapped_column(BigInteger, default=0)
    log_hash: Mapped[str] = mapped_column(String(32), default="")   # uint64 as string
    log_path: Mapped[str] = mapped_column(String(255), default="")
    created: Mapped[datetime] = mapped_column(DateTime(timezone=True), default=_now)
    participants: Mapped[list["Participant"]] = relationship(
        back_populates="match", order_by="Participant.rank")


class Participant(Base):
    __tablename__ = "participants"
    id: Mapped[int] = mapped_column(primary_key=True)
    match_id: Mapped[int] = mapped_column(ForeignKey("matches.id"))
    strategy_id: Mapped[int | None] = mapped_column(ForeignKey("strategies.id"), nullable=True)
    name: Mapped[str] = mapped_column(String(120))     # house bot if strategy_id is None
    seat: Mapped[int] = mapped_column(Integer)
    position: Mapped[int] = mapped_column(BigInteger)
    cash: Mapped[int] = mapped_column(BigInteger)
    pnl: Mapped[int] = mapped_column(BigInteger)
    rank: Mapped[int] = mapped_column(Integer)
    maker_volume: Mapped[int] = mapped_column(BigInteger, default=0)   # liquidity provided
    spread_earned: Mapped[int] = mapped_column(BigInteger, default=0)  # maker edge vs. fair
    # D-C5: non-empty = the host meter tripped on tamper and this seat forfeited
    # the rest of the match (reason, e.g. "meter-touched"/"forbidden-call"). Kept
    # so a forfeit is recorded and auditable, not silently discarded.
    cheat: Mapped[str] = mapped_column(String(40), default="")
    # Callbacks of this strategy that raised in this match (each one was skipped,
    # the match went on), and what the first of them said. Shown on the match
    # page, so the author can see why their strategy did nothing.
    errors: Mapped[int] = mapped_column(Integer, default=0)
    error: Mapped[str] = mapped_column(String(200), default="")
    match: Mapped["Match"] = relationship(back_populates="participants")
