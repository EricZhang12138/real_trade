"""SQLAlchemy engine/session. SQLite in dev, Postgres in prod (same models)."""
from sqlalchemy import create_engine, inspect, text
from sqlalchemy.orm import DeclarativeBase, sessionmaker

from .config import DB_URL, ensure_dirs

ensure_dirs()


class Base(DeclarativeBase):
    pass


engine = create_engine(DB_URL, future=True)
SessionLocal = sessionmaker(bind=engine, expire_on_commit=False, future=True)


def _auto_add_columns():
    """Forward-only additive migration: ADD COLUMN for any mapped, non-PK column
    missing from an existing table. ``create_all`` only CREATEs new tables; it
    never ALTERs an existing one, so a DB that predates an added column (league
    keys, Match.runtime, Participant.cheat, …) otherwise throws a cryptic
    "no such column" mid-request. Both SQLite and Postgres support ALTER TABLE
    ADD COLUMN. This does NOT cover structural changes (a new PRIMARY KEY column,
    type changes); those still need a real migration or a reseed — but it turns
    the common additive case from a crash into a transparent upgrade. Each column
    is attempted independently so one failure can't brick startup."""
    insp = inspect(engine)
    tables = set(insp.get_table_names())
    for table in Base.metadata.sorted_tables:
        if table.name not in tables:
            continue                                   # create_all will make it
        have = {c["name"] for c in insp.get_columns(table.name)}
        for col in table.columns:
            if col.name in have or col.primary_key:
                continue
            type_sql = col.type.compile(dialect=engine.dialect)
            default = getattr(col.default, "arg", None) if col.default is not None else None
            clause = f'ADD COLUMN {col.name} {type_sql}'
            if isinstance(default, bool):
                clause += f" DEFAULT {int(default)}"
            elif isinstance(default, (int, float)):
                clause += f" DEFAULT {default}"
            elif isinstance(default, str):
                clause += f" DEFAULT '{default}'"
            try:
                with engine.begin() as conn:
                    conn.execute(text(f"ALTER TABLE {table.name} {clause}"))
            except Exception:
                pass                                   # never let a migration brick startup


def init_db():
    from . import models  # noqa: F401  (register mappers)
    Base.metadata.create_all(engine)
    _auto_add_columns()


def get_session():
    return SessionLocal()
