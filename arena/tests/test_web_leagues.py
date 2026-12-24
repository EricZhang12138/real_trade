"""League-aware web routes: every board renders per league, unknown leagues
fall back to the default instead of erroring, and the tabs are present.
Run: PYTHONPATH=arena/src python arena/tests/test_web_leagues.py
"""
import os
import sys
import tempfile

os.environ["TP_DATA"] = tempfile.mkdtemp(prefix="tp_webleague_test_")  # before arena imports

from fastapi.testclient import TestClient   # noqa: E402

from arena.web.app import app               # noqa: E402

_fail = 0
def check(c, m):
    global _fail
    print(f"  {'ok  ' if c else 'FAIL'}  {m}")
    _fail += 0 if c else 1


def main():
    c = TestClient(app)
    for url in ("/leaderboard", "/leaderboard?league=l1m", "/leaderboard?league=bogus",
                "/leaderboard/mm", "/leaderboard/mm?league=l1m", "/matches", "/datasets"):
        r = c.get(url, follow_redirects=True)
        check(r.status_code == 200, f"GET {url} -> {r.status_code}")

    body = c.get("/leaderboard").text
    if sys.version_info >= (3, 12):
        check("league=l0" in body and "league=l1m" in body, "league tabs render on the leaderboard")
    else:   # no metered league before Python 3.12 (arena.config.METERED_LEAGUE_OK)
        check("league=l0" in body and "league=l1m" not in body,
              "only the unmetered league has a tab on this Python")
    body = c.get("/leaderboard/mm?league=l1m").text
    check("league=l0" in body, "MM board keeps the tabs when filtered")

    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
