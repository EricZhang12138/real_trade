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
    version: Mapped[int] = mapped_column(Integer, default=1)
    status: Mapped[str] = mapped_column(String(20), default=VALIDATED)
    created: Mapped[datetime] = mapped_column(DateTime(timezone=True), default=_now)
    owner: Mapped["User"] = relationship(back_populates="strategies")
    rating: Mapped["Rating"] = relationship(back_populates="strategy", uselist=False)


class Rating(Base):
    __tablename__ = "ratings"
    strategy_id: Mapped[int] = mapped_column(ForeignKey("strategies.id"), primary_key=True)
    rating: Mapped[float] = mapped_column(Float, default=1000.0)
    matches_played: Mapped[int] = mapped_column(Integer, default=0)
    avg_profit: Mapped[float] = mapped_column(Float, default=0.0)
    strategy: Mapped["Strategy"] = relationship(back_populates="rating")


class Match(Base):
    __tablename__ = "matches"
    id: Mapped[int] = mapped_column(primary_key=True)
    seed: Mapped[int] = mapped_column(BigInteger)
    steps: Mapped[int] = mapped_column(Integer)
    status: Mapped[str] = mapped_column(String(20), default="done")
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
    match: Mapped["Match"] = relationship(back_populates="participants")
