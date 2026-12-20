"""SQLAlchemy engine/session. SQLite in dev, Postgres in prod (same models)."""
from sqlalchemy import create_engine
from sqlalchemy.orm import DeclarativeBase, sessionmaker

from .config import DB_URL, ensure_dirs

ensure_dirs()


class Base(DeclarativeBase):
    pass


engine = create_engine(DB_URL, future=True)
SessionLocal = sessionmaker(bind=engine, expire_on_commit=False, future=True)


def init_db():
    from . import models  # noqa: F401  (register mappers)
    Base.metadata.create_all(engine)


def get_session():
    return SessionLocal()
