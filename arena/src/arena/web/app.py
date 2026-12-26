"""FastAPI arena: accounts, upload, leaderboard, matches, match pages.

Server-rendered (Jinja). Dev auth is email-only (prod adds a magic-link); the
sandbox + scheduler are the same code the backend tests exercise.
"""
import os
import pathlib
from urllib.parse import quote_plus

from fastapi import Depends, FastAPI, Form, HTTPException, Request
from fastapi.responses import FileResponse, HTMLResponse, RedirectResponse, Response
from fastapi.templating import Jinja2Templates
from sqlalchemy import func
from starlette.middleware.sessions import SessionMiddleware

from .. import backtest, review, scheduler, validation
from ..config import (ADMIN_EMAILS, DATA_LEVELS, DEFAULT_LEAGUE, IS_PROD, KINDS, LEAGUES, SANDBOX_BACKEND,
                      SESSION_SECRET, STEP_TIMEOUT_S, check_prod_config, leagues_of)
from ..db import get_session, init_db
from ..models import ACTIVE, RETIRED, VALIDATED, Match, Participant, Rating, Strategy, User
from ..sandbox import get_sandbox

BASE = pathlib.Path(__file__).resolve().parent
templates = Jinja2Templates(directory=str(BASE / "templates"))

check_prod_config()                      # fail closed on an unsafe prod deploy
app = FastAPI(title="Trading Playground Arena")
# Signed-cookie session is the sole auth, so the key must not be a public constant
# (env-sourced, fail-closed in prod). SameSite=lax blunts cross-site POST/CSRF;
# https_only marks the cookie Secure in prod.
app.add_middleware(SessionMiddleware, secret_key=SESSION_SECRET,
                   same_site="lax", https_only=IS_PROD)
init_db()

# bright, saturated hues — legible as thin chart lines on the dark panel
_PALETTE = ["#60a5fa", "#f472b6", "#4ade80", "#fbbf24", "#22d3ee", "#c084fc", "#f87171"]

BACKTEST_STEPS = 1000        # web backtests stay short so the request returns quickly
PREVIEW_ROWS = 20            # step rows shown inline on the log-preview page (then "download for full")
EXAMPLE_CODE = """from tradingplayground import Strategy, Side


class MyStrategy(Strategy):
    def on_start(self, config):
        self.mid = config.mu                 # the opening price

    def on_step(self, obs):
        for o in obs.own_orders:
            self.cancel(o.id)
        # Nobody tells you the price. Use the middle of everyone else's quotes.
        if obs.others_mid is not None:
            self.mid = obs.others_mid
        ref = self.mid - 4 * obs.position
        self.limit(Side.BUY,  ref - 25, 5)
        self.limit(Side.SELL, ref + 25, 5)
"""


# What a player hands in for the L2a league: the engine's own example.
_EXAMPLE_CPP_FILE = BASE.parents[3] / "engine" / "examples" / "l2a_example_bot.cpp"
EXAMPLE_CPP = _EXAMPLE_CPP_FILE.read_text() if _EXAMPLE_CPP_FILE.exists() else \
    '#include "tp/l2a_sdk.hpp"\n\nclass Bot : public tp::L2aBot {\nprotected:\n' \
    '    void on_tick(const tp::TickMd& t) override {}\n};\n'


def _kind(kind: str) -> str:
    return kind if kind in KINDS else "py"


def get_db():
    db = get_session()
    try:
        yield db
    finally:
        db.close()


def current_user(request: Request, db):
    uid = request.session.get("uid")
    return db.get(User, uid) if uid else None


def _ctx(request, db, **kw):
    kw["request"] = request
    kw["user"] = current_user(request, db)
    return kw


@app.get("/", response_class=HTMLResponse)
def home():
    return RedirectResponse("/leaderboard", status_code=303)


def _league(league: str) -> str:
    return league if league in LEAGUES else DEFAULT_LEAGUE


@app.get("/leaderboard", response_class=HTMLResponse)
def leaderboard(request: Request, msg: str = "", league: str = DEFAULT_LEAGUE,
                db=Depends(get_db)):
    league = _league(league)
    rows = (db.query(Strategy.name.label("name"), User.email.label("email"),
                     Rating.rating.label("rating"), Rating.matches_played.label("played"),
                     Rating.avg_profit.label("avg_profit"))
            .join(Rating, (Rating.strategy_id == Strategy.id) & (Rating.league == league))
            .join(User, User.id == Strategy.owner_id)
            .filter(Strategy.status == ACTIVE)
            .order_by(Rating.rating.desc()).all())
    # Ratings earned at another data level are not comparable with today's. If
    # this league's level was changed without a new board, say so.
    played = {lv for (lv,) in db.query(Match.data_level).filter(Match.league == league).distinct()}
    return templates.TemplateResponse(
        request, "leaderboard.html",
        _ctx(request, db, rows=rows, msg=msg, league=league, leagues=LEAGUES,
             data_level=DATA_LEVELS[league], other_levels=sorted(played - {DATA_LEVELS[league]})))


@app.get("/leaderboard/mm", response_class=HTMLResponse)
def mm_board(request: Request, league: str = DEFAULT_LEAGUE, db=Depends(get_db)):
    # Second board (PRD): rank liquidity provision by spread earned + volume
    # quoted — per league, like every other number here [D-LG4].
    league = _league(league)
    rows = (db.query(Strategy.name.label("name"), User.email.label("email"),
                     func.coalesce(func.sum(Participant.spread_earned), 0).label("spread"),
                     func.coalesce(func.sum(Participant.maker_volume), 0).label("volume"),
                     func.count(Participant.id).label("matches"))
            .join(User, User.id == Strategy.owner_id)
            .join(Participant, Participant.strategy_id == Strategy.id)
            .join(Match, Match.id == Participant.match_id)
            .filter(Strategy.status == ACTIVE, Match.league == league)
            .group_by(Strategy.id, Strategy.name, User.email)
            .order_by(func.sum(Participant.spread_earned).desc()).all())
    return templates.TemplateResponse(
        request, "mm_board.html", _ctx(request, db, rows=rows, league=league, leagues=LEAGUES))


@app.get("/login", response_class=HTMLResponse)
def login_form(request: Request, db=Depends(get_db)):
    return templates.TemplateResponse(request, "login.html", _ctx(request, db, error=""))


@app.post("/login")
def login(request: Request, email: str = Form(...), adult: str = Form(default=""),
          db=Depends(get_db)):
    if adult != "on":
        return templates.TemplateResponse(
            request, "login.html", _ctx(request, db, error="You must confirm you are an adult."))
    user = db.query(User).filter_by(email=email).first()
    if not user:
        user = User(email=email)
        db.add(user)
        db.commit()
    request.session["uid"] = user.id
    return RedirectResponse("/upload", status_code=303)


@app.get("/logout")
def logout(request: Request):
    request.session.clear()
    return RedirectResponse("/leaderboard", status_code=303)


def _upload_page(request, db, kind, name, code, error="", result=None):
    return templates.TemplateResponse(
        request, "upload.html",
        _ctx(request, db, name=name, code=code, error=error, result=result, kind=kind, kinds=KINDS))


@app.get("/upload", response_class=HTMLResponse)
def upload_form(request: Request, kind: str = "py", db=Depends(get_db)):
    if not current_user(request, db):
        return RedirectResponse("/login", status_code=303)
    kind = _kind(kind)
    return _upload_page(request, db, kind, "my-bot" if kind == "cpp" else "my-strategy",
                        EXAMPLE_CPP if kind == "cpp" else EXAMPLE_CODE)


@app.post("/backtest", response_class=HTMLResponse)
def backtest_route(request: Request, name: str = Form(...), code: str = Form(...),
                   matches: int = Form(default=5), kind: str = Form(default="py"), db=Depends(get_db)):
    if not current_user(request, db):
        return RedirectResponse("/login", status_code=303)
    if _kind(kind) == "cpp":
        # A real-time match cannot be played here: it needs the L2a machine and its cores.
        return _upload_page(request, db, "cpp", name, code,
                            error="There is no backtest for a C++ bot. Run it against the house bots "
                                  "on your own machine with the engine's l2_market.")
    k = max(1, min(20, matches))                      # bound the per-request work
    sb = get_sandbox(SANDBOX_BACKEND, step_timeout=STEP_TIMEOUT_S)
    ok, reason = validation.validate_code(code, sb)   # clean error before the long run
    if not ok:
        return _upload_page(request, db, "py", name, code, error=f"Cannot backtest: {reason}")
    result = backtest.backtest_code(code, seeds=k, steps=BACKTEST_STEPS, sandbox=sb)
    return _upload_page(request, db, "py", name, code, result=result)


@app.post("/upload")
def upload(request: Request, name: str = Form(...), code: str = Form(...),
           kind: str = Form(default="py"), db=Depends(get_db)):
    user = current_user(request, db)
    if not user:
        return RedirectResponse("/login", status_code=303)
    kind = _kind(kind)
    ok, reason = validation.validate_strategy(code, kind, get_sandbox(SANDBOX_BACKEND))
    if not ok:
        return _upload_page(request, db, kind, name, code, error=f"Rejected: {reason}")
    # Validation only proves the code runs safely; it does NOT start competing.
    # The owner promotes it to ACTIVE from /mine when they're ready.
    st = Strategy(owner_id=user.id, name=name, code=code, kind=kind, status=VALIDATED)
    db.add(st)
    db.flush()
    for lg in leagues_of(kind):   # one rating per league it can play in: tiers never share a board
        db.add(Rating(strategy_id=st.id, league=lg, rating=1000.0))
    db.commit()
    return RedirectResponse("/mine?msg=Validated+" + name + "+%E2%80%94+not+competing+yet", status_code=303)


@app.get("/mine", response_class=HTMLResponse)
def my_strategies(request: Request, msg: str = "", db=Depends(get_db)):
    user = current_user(request, db)
    if not user:
        return RedirectResponse("/login", status_code=303)
    strats = (db.query(Strategy).filter_by(owner_id=user.id)
              .order_by(Strategy.created.desc()).all())
    return templates.TemplateResponse(
        request, "mine.html", _ctx(request, db, strats=strats, msg=msg, ACTIVE=ACTIVE))


@app.post("/strategy/{sid}/compete")
def set_competing(sid: int, request: Request, db=Depends(get_db)):
    user = current_user(request, db)
    if not user:
        return RedirectResponse("/login", status_code=303)
    st = db.get(Strategy, sid)
    if not st or st.owner_id != user.id:
        raise HTTPException(404)
    if st.status not in (VALIDATED, RETIRED):
        return RedirectResponse("/mine?msg=Only+a+validated+strategy+can+compete", status_code=303)
    # It was checked when it was uploaded. The rules, or a league's data level,
    # may have changed since: what would be refused today does not start competing.
    ok, reason = validation.validate_strategy(st.code, st.kind, get_sandbox(SANDBOX_BACKEND))
    if not ok:
        return RedirectResponse("/mine?msg=" + quote_plus(f"{st.name} cannot compete: {reason}"[:300]), status_code=303)
    # One active strategy per player and kind (the collusion guard): retire the
    # current pick of the same kind. A Python strategy and a C++ bot play in
    # different leagues, so a player may have one of each competing.
    for s in db.query(Strategy).filter_by(owner_id=user.id, status=ACTIVE, kind=st.kind):
        s.status = RETIRED
    st.status = ACTIVE
    db.commit()
    return RedirectResponse("/mine?msg=" + st.name + "+is+now+competing", status_code=303)


@app.get("/matches", response_class=HTMLResponse)
def matches(request: Request, db=Depends(get_db)):
    ms = db.query(Match).order_by(Match.id.desc()).limit(50).all()
    data = []
    for m in ms:
        parts = m.participants                       # ordered by rank; forces load in-session
        data.append({"id": m.id, "seed": m.seed, "status": m.status, "league": m.league,
                     "n": len(parts),
                     "winner": parts[0].name if parts else ("not played" if m.status == "failed" else "-")})
    return templates.TemplateResponse(request, "matches.html", _ctx(request, db, matches=data))


def _is_admin(user) -> bool:
    # Dev: any logged-in user may drive rounds (keeps the local flow simple).
    # Prod: the actor's email must be in the TP_ADMIN_EMAILS allow-list.
    if user is None:
        return False
    return (not IS_PROD) or (user.email.lower() in ADMIN_EMAILS)


@app.post("/admin/run-round")
def run_round(request: Request, db=Depends(get_db)):
    # One round per league: the same ACTIVE strategies compete under every
    # physics; each round rates only its own league's board.
    user = current_user(request, db)
    if not _is_admin(user):
        if user is None:
            return RedirectResponse("/login", status_code=303)
        raise HTTPException(403, "admin only")
    created = []
    for lg in LEAGUES:
        if lg == "l2a":
            # Real-time matches on the L2a machine, with the league's own length
            # and seats. Each match draws its own seed over there.
            created += scheduler.schedule_round(db, None, league=lg)
            continue
        # No round seed given: the scheduler draws one at random, so nobody can
        # know a match's seed (and with it the hidden fair price) ahead of time.
        created += scheduler.schedule_round(db, get_sandbox(SANDBOX_BACKEND),
                                            players_per_match=3, repeats=1, steps=1500,
                                            league=lg)
    return RedirectResponse(f"/matches?ran={len(created)}", status_code=303)


def _chart(parts, series, w=760, h=220, pad=26):
    allv = [v for s in series.values() for v in s]
    if not allv:
        return None
    lo, hi = min(allv), max(allv)
    if hi == lo:
        hi = lo + 1
    lines = []
    for i, p in enumerate(parts):
        s = series.get(p.seat)
        if not s:
            continue
        n = len(s)
        stride = max(1, n // 150)
        pts = []
        for j in range(0, n, stride):
            x = pad + (w - 2 * pad) * (j / (n - 1) if n > 1 else 0)
            y = pad + (h - 2 * pad) * (1 - (s[j] - lo) / (hi - lo))
            pts.append(f"{x:.1f},{y:.1f}")
        lines.append({"name": p.name, "color": _PALETTE[i % len(_PALETTE)],
                      "points": " ".join(pts)})
    return {"w": w, "h": h, "lo": int(lo), "hi": int(hi), "lines": lines}


@app.get("/match/{mid}", response_class=HTMLResponse)
def match_detail(mid: int, request: Request, db=Depends(get_db)):
    m = db.get(Match, mid)
    if not m:
        raise HTTPException(404)
    parts = m.participants
    chart = None
    try:
        _h, steps, _r = review.load_log(m.log_path)
        _fair, series = review.pnl_series(steps, [p.seat for p in parts])
        chart = _chart(parts, series)
    except Exception:
        chart = None
    def _note(p):
        # What went wrong for this seat, if anything: so an author can see why
        # their strategy did nothing.
        if p.cheat:
            return f"forfeited: {p.cheat}"
        if p.errors:
            return f"raised on {p.errors} callback{'s' if p.errors != 1 else ''}: {p.error}"
        return p.error                               # an L2a seat: what went wrong for its bot, if anything
    parts_data = [{"rank": p.rank, "name": p.name, "position": p.position, "pnl": p.pnl,
                   "note": _note(p)}
                  for p in parts]
    info = {"id": m.id, "seed": m.seed, "final_fair": m.final_fair, "steps": m.steps,
            "league": m.league, "runtime": m.runtime, "data_level": m.data_level,
            "status": m.status, "note": m.note}
    return templates.TemplateResponse(
        request, "match.html", _ctx(request, db, m=info, parts=parts_data, chart=chart))


@app.get("/match/{mid}/log")
def match_log(mid: int, db=Depends(get_db)):
    m = db.get(Match, mid)
    if not m or not m.log_path:
        raise HTTPException(404)
    return FileResponse(m.log_path, media_type="application/x-ndjson",
                        filename=f"match_{mid}.jsonl")


@app.get("/match/{mid}/log/preview", response_class=HTMLResponse)
def match_log_preview(mid: int, request: Request, db=Depends(get_db)):
    """Render the header + first PREVIEW_ROWS step rows as a formatted table, so
    the log can be read in the browser without downloading the whole file."""
    import json
    m = db.get(Match, mid)
    if not m or not m.log_path or not os.path.exists(m.log_path):
        raise HTTPException(404)
    header, steps, total = None, [], 0
    with open(m.log_path) as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            total += 1
            if header is None:
                header = json.loads(line)
            elif len(steps) < PREVIEW_ROWS:
                rec = json.loads(line)
                if "t" in rec:                               # L0 step row
                    steps.append(rec)
                elif rec.get("k") in ("tk", "t2"):           # L1/L2a tick row
                    steps.append({"t": rec.get("ts", 0), "fair": rec.get("fair", 0),
                                  "b": rec.get("b", []), "a": rec.get("a", []),
                                  "x": [], "r": []})
    info = {"id": m.id, "seed": m.seed, "steps": m.steps, "log_hash": m.log_hash,
            "shown": len(steps), "total": total, "league": m.league}
    return templates.TemplateResponse(
        request, "log_preview.html", _ctx(request, db, m=info, header=header, steps=steps))


def _file_size(path):
    try:
        return os.path.getsize(path)
    except OSError:
        return 0


@app.get("/datasets", response_class=HTMLResponse)
def datasets(request: Request, db=Depends(get_db)):
    ms = (db.query(Match).filter(Match.status == "done", Match.log_path != "")
          .order_by(Match.id.desc()).limit(100).all())
    data = [{"id": m.id, "seed": m.seed, "steps": m.steps, "log_hash": m.log_hash,
             "league": m.league, "size": _file_size(m.log_path)} for m in ms]
    return templates.TemplateResponse(request, "datasets.html", _ctx(request, db, matches=data))


@app.get("/datasets/bundle")
def datasets_bundle(db=Depends(get_db)):
    import io
    import json
    import tarfile
    cap = 50
    ms = (db.query(Match).filter(Match.status == "done", Match.log_path != "")
          .order_by(Match.id.desc()).limit(cap).all())
    buf = io.BytesIO()
    index = {"count": 0, "cap": cap, "matches": []}
    with tarfile.open(fileobj=buf, mode="w:gz") as tar:
        for m in ms:
            if not os.path.exists(m.log_path):
                continue
            arc = f"match_{m.id}.jsonl"
            tar.add(m.log_path, arcname=arc)
            index["matches"].append({"id": m.id, "seed": m.seed, "steps": m.steps,
                                     "log_hash": m.log_hash, "file": arc})
        index["count"] = len(index["matches"])
        payload = json.dumps(index, indent=2).encode()
        info = tarfile.TarInfo("index.json")
        info.size = len(payload)
        tar.addfile(info, io.BytesIO(payload))
    return Response(content=buf.getvalue(), media_type="application/gzip",
                    headers={"Content-Disposition": "attachment; filename=tp_datasets.tar.gz"})
