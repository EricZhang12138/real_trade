"""Web smoke test via TestClient. Exercises login -> upload (valid + rejected)
-> run a round -> leaderboard/matches/match pages/log download. Throwaway DB.
Run: PYTHONPATH=arena/src python arena/tests/test_web.py
"""
import os
import sys
import tempfile

os.environ["TP_DATA"] = tempfile.mkdtemp(prefix="tp_web_test_")

from fastapi.testclient import TestClient     # noqa: E402
from arena.web.app import app                 # noqa: E402

client = TestClient(app)

_fail = 0
def check(c, m):
    global _fail
    print(f"  {'ok  ' if c else 'FAIL'}  {m}")
    _fail += 0 if c else 1

GOOD = ("from tradingplayground import Strategy, Side\n"
        "class S(Strategy):\n"
        "    def on_start(self, config):\n"
        "        self.mid = config.mu\n"
        "    def on_step(self, obs):\n"
        "        for o in obs.own_orders: self.cancel(o.id)\n"
        "        if obs.others_mid is not None: self.mid = obs.others_mid\n"
        "        ref = self.mid - 4 * obs.position\n"
        "        self.limit(Side.BUY, ref-25, 5); self.limit(Side.SELL, ref+25, 5)\n")


def main():
    r = client.get("/leaderboard")
    check(r.status_code == 200, "leaderboard loads when empty")

    r = client.post("/login", data={"email": "a@x.com", "adult": "on"}, follow_redirects=False)
    check(r.status_code == 303, "login sets a session and redirects")

    r = client.post("/upload", data={"name": "mm", "code": GOOD}, follow_redirects=False)
    check(r.status_code == 303, "valid strategy is accepted")

    r = client.post("/upload", data={"name": "bad", "code": "def oops(:\n"})
    check("Rejected" in r.text, "invalid strategy is rejected (sandboxed validation)")

    r = client.post("/backtest", data={"name": "mm", "code": GOOD, "matches": "2"})
    check(r.status_code == 200 and "profitable" in r.text, "backtest runs and shows results inline")

    r = client.post("/backtest", data={"name": "bad", "code": "def oops(:\n", "matches": "2"})
    check("Cannot backtest" in r.text, "backtest rejects broken code cleanly")

    # Upload validates but does not compete; the owner must promote it.
    r = client.post("/strategy/1/compete", follow_redirects=False)
    check(r.status_code == 303, "validated strategy is promoted to competing")

    r = client.post("/admin/run-round", follow_redirects=False)
    check(r.status_code == 303, "a scheduling round runs")

    r = client.get("/matches")
    check(r.status_code == 200 and "Match" in r.text, "matches page lists matches")

    r = client.get("/match/1")
    check(r.status_code == 200 and "Standings" in r.text, "match page renders (chart + standings)")

    r = client.get("/match/1/log")
    check(r.status_code == 200 and r.text.startswith("{"), "canonical log downloads")

    r = client.get("/match/1/log/preview")
    check(r.status_code == 200 and "text/html" in r.headers.get("content-type", "")
          and "log preview" in r.text and "fair" in r.text
          and "Download the full log" in r.text,
          "log preview renders inline (header + rows, no forced download)")

    r = client.get("/leaderboard")
    check("mm" in r.text, "leaderboard shows the uploaded strategy")

    # A strategy chooses the text of its own errors, and the match page shows
    # the first one. It must come out as text, never as markup.
    loud = GOOD + "        if obs.step == 3: raise ValueError('<script>alert(1)</script>')\n"
    r = client.post("/upload", data={"name": "loud", "code": loud}, follow_redirects=False)
    check(r.status_code == 303, "a strategy that raises later in the match is accepted")
    client.post("/strategy/2/compete", follow_redirects=False)
    client.post("/admin/run-round", follow_redirects=False)
    pages = []
    for i in range(1, 50):
        r = client.get(f"/match/{i}")
        if r.status_code != 200:
            break
        pages.append(r.text)
    shown = [p for p in pages if "raised on" in p]
    check(bool(shown) and all("&lt;script&gt;" in p and "<script>alert(1)" not in p for p in shown),
          f"an error message is shown on the match page as text, not markup ({len(shown)} page(s))")

    r = client.get("/leaderboard/mm")
    check(r.status_code == 200 and "Spread earned" in r.text and "mm" in r.text,
          "market-making board renders the maker's spread/volume")

    r = client.get("/datasets")
    check(r.status_code == 200 and "Datasets" in r.text, "datasets catalog lists match logs")

    import io
    import tarfile
    r = client.get("/datasets/bundle")
    bundle_ok = False
    try:
        with tarfile.open(fileobj=io.BytesIO(r.content), mode="r:gz") as tf:
            bundle_ok = r.status_code == 200 and "index.json" in tf.getnames()
    except Exception:
        bundle_ok = False
    check(bundle_ok, "dataset bundle downloads as a valid tar.gz with index.json")

    print(f"\n{'PASS' if _fail == 0 else 'FAIL'} — {_fail} failed check(s)")
    return 1 if _fail else 0


if __name__ == "__main__":
    sys.exit(main())
