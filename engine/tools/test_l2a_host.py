#!/usr/bin/env python3
"""Tests of tools/l2a_host.py: compiling what a player hands in, and a match.

Where the machine has a fence (Linux with bubblewrap), the hostile sources are
compiled inside it, and the same sources are tried without it to show that the
test would notice a fence that was not there. Where it has none (the Mac),
only our own example is compiled and played.

    TP_L2A_BUILD=<engine build dir> python3 tools/test_l2a_host.py
"""
import fcntl
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import time
import unittest

TOOLS = pathlib.Path(__file__).resolve().parent
ENGINE = TOOLS.parent
EXAMPLE = (ENGINE / "examples" / "l2a_example_bot.cpp").read_text()
WORK = tempfile.mkdtemp(prefix="tp_l2a_test_")
ENV = dict(os.environ, TP_L2A_WORK=WORK, TP_L2A_COMPILE_SECONDS="25")


def tool(what, stdin, *flags):
    p = subprocess.run([sys.executable, str(TOOLS / "l2a_host.py"), what, *flags], input=stdin,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=ENV)
    head, _, rest = p.stdout.partition(b"\n")
    return json.loads(head), rest


FENCE = tool("fence", b"")[0]
MODE = () if FENCE["fence"] else ("--no-fence",)


def build(source, *flags):
    return tool("build", source.encode(), *flags)[0]


BOT = "#include \"tp/l2a_sdk.hpp\"\nclass Bot : public tp::L2aBot {};\n"


class Compile(unittest.TestCase):
    def test_the_example_compiles_and_the_same_text_is_built_once(self):
        first = build(EXAMPLE, *MODE)
        self.assertTrue(first["ok"], first["said"])
        t0 = time.time()
        self.assertTrue(build(EXAMPLE, *MODE)["ok"])
        self.assertLess(time.time() - t0, 2.0)                # found, not compiled again

    def test_what_is_not_a_bot_is_refused_with_the_compilers_words(self):
        r = build("class Bot { int x = ; };\n", *MODE)
        self.assertFalse(r["ok"])
        self.assertIn("bot.cpp", r["said"])
        self.assertFalse(build("int nothing_here;\n", *MODE)["ok"])                   # no class Bot
        self.assertFalse(build(BOT + "int main() { return 0; }\n", *MODE)["ok"])      # a main of its own
        self.assertFalse(build("x" * (300 * 1024), *MODE)["ok"])                      # too long
        self.assertFalse(tool("build", b"\xff\xfe\x00class Bot {};", *MODE)[0]["ok"]) # not text


@unittest.skipUnless(FENCE["fence"], "this machine has no fence")
class HostileSource(unittest.TestCase):
    """A source file that tries to read our files, or never to finish."""

    @classmethod
    def setUpClass(cls):
        # A file of ours, outside anything the compiler has to see. It is valid
        # C++, so including it works wherever it can be read.
        cls.secret = pathlib.Path(WORK) / "ours.txt"
        cls.secret.write_text("int tp_secret_7b1f = 1;\n")

    def test_it_cannot_include_a_file_of_ours(self):
        peek = '#include "%s"\n' % self.secret + BOT
        self.assertTrue(build(peek, "--no-fence")["ok"])       # without the fence this works: the test can tell
        r = build(peek)
        self.assertFalse(r["ok"])
        self.assertNotIn("tp_secret_7b1f", r["said"])

    def test_it_cannot_read_a_file_of_ours_through_the_assembler(self):
        peek = BOT + 'asm(".incbin \\"%s\\"");\n' % self.secret
        self.assertTrue(build(peek, "--no-fence")["ok"])
        self.assertFalse(build(peek)["ok"])

    def test_there_is_nothing_else_to_include(self):
        # Also not the rest of /usr: only the compiler's own folders are in view.
        elsewhere = [p for p in ("/usr/share/common-licenses/GPL-3", "/usr/share/dict/words",
                                 "/usr/local/bin", "/usr/src", "/usr/share") if os.path.exists(p)]
        self.assertTrue(elsewhere)
        for path in ["/etc/passwd", "/proc/self/environ", "/proc/1/cmdline", "/dev/urandom",
                     str(pathlib.Path.home() / ".ssh" / "id_ed25519"), str(pathlib.Path.home() / ".bashrc")] + elsewhere:
            r = build('#include "%s"\n' % path + BOT)
            self.assertFalse(r["ok"], path)
            self.assertIn("No such file", r["said"], path)

    def test_a_compile_that_never_ends_is_stopped(self):
        # Ten to the power of nine copies of a statement.
        bomb = "#define A(x) x x x x x x x x x x\n" + BOT + "int f() { int i = 0; " \
               "A(A(A(A(A(A(A(A(A(++i;))))))))) return i; }\n"
        t0 = time.time()
        r = build(bomb)
        self.assertFalse(r["ok"])
        self.assertLess(time.time() - t0, 60)
        time.sleep(0.5)
        left = subprocess.run(["pgrep", "-u", str(os.getuid()), "-x", "cc1plus"], stdout=subprocess.PIPE).stdout
        self.assertEqual(left, b"")                            # and nothing of it is left running

    def test_a_compile_that_wants_too_much_is_stopped(self):
        huge_output = BOT + "char big[1 << 28] = {1};\n"       # a quarter of a gigabyte of program
        self.assertFalse(build(huge_output)["ok"])
        huge_memory = BOT + "template <int N> struct T { T<N - 1> a, b; char c[1 << 20]; };\n" \
                            "template <> struct T<0> { char c; };\nT<800> t;\nint g() { return sizeof t; }\n"
        self.assertFalse(build(huge_memory)["ok"])

    def test_what_comes_out_needs_no_file_but_itself(self):
        # In a folder of its own, so that the one program in it is this one.
        work = tempfile.mkdtemp(prefix="tp_l2a_test_static_")
        p = subprocess.run([sys.executable, str(TOOLS / "l2a_host.py"), "build"], input=EXAMPLE.encode(),
                           stdout=subprocess.PIPE, env=dict(ENV, TP_L2A_WORK=work))
        self.assertTrue(json.loads(p.stdout)["ok"])
        bots = list((pathlib.Path(work) / "bots").glob("*/bot"))
        self.assertEqual(len(bots), 1)
        self.assertIn(b"statically linked", subprocess.run(["file", str(bots[0])], stdout=subprocess.PIPE).stdout)


class OneThingAtATime(unittest.TestCase):
    def test_a_compile_waits_while_the_machine_is_taken(self):
        os.makedirs(WORK, exist_ok=True)
        with open(os.path.join(WORK, "lock"), "w") as held:
            fcntl.flock(held, fcntl.LOCK_EX)                   # as a match holds it while it is played
            p = subprocess.Popen([sys.executable, str(TOOLS / "l2a_host.py"), "build", *MODE], stdin=subprocess.PIPE,
                                 stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=ENV)
            p.stdin.write((BOT + "// waits its turn\n").encode())
            p.stdin.close()
            time.sleep(2.0)
            self.assertIsNone(p.poll())                        # still waiting
            self.assertEqual(list(pathlib.Path(WORK).glob("bots/building-*")), [])   # and it has not begun
        self.assertTrue(json.loads(p.stdout.read())["ok"])     # released: it goes ahead
        p.wait()

    def test_built_bots_do_not_pile_up(self):
        work = tempfile.mkdtemp(prefix="tp_l2a_test_few_")
        env = dict(ENV, TP_L2A_WORK=work, TP_L2A_MAX_BOTS="2")
        for i in range(4):
            p = subprocess.run([sys.executable, str(TOOLS / "l2a_host.py"), "build", *MODE],
                               input=(BOT + "// number %d\n" % i).encode(), stdout=subprocess.PIPE, env=env)
            self.assertTrue(json.loads(p.stdout)["ok"])
            time.sleep(0.05)
        self.assertEqual(len(list((pathlib.Path(work) / "bots").glob("*/bot"))), 2)
        # A bot that was thrown away is simply built again.
        p = subprocess.run([sys.executable, str(TOOLS / "l2a_host.py"), "build", *MODE],
                           input=(BOT + "// number 0\n").encode(), stdout=subprocess.PIPE, env=env)
        self.assertTrue(json.loads(p.stdout)["ok"])


class Match(unittest.TestCase):
    def test_two_handed_in_bots_play_a_match(self):
        job = {"bots": [{"name": "alice (#1)", "source": EXAMPLE},
                        {"name": "bob (#2)", "source": EXAMPLE + "// a second player\n"}],
               "ticks": 1500, "interval_ns": 1000000, "data_level": 2}
        r, log = tool("match", json.dumps(job).encode(), *MODE)
        self.assertTrue(r["ok"], r)
        self.assertTrue(r["replays"])
        self.assertEqual(r["fenced"], FENCE["fence"])
        self.assertGreater(r["seed"], 0)
        players = [o for o in r["outcomes"] if "joined" in o]
        self.assertEqual(sorted(o["name"] for o in players), ["alice (#1)", "bob (#2)"])
        for o in players:
            self.assertTrue(o["joined"], o)
            self.assertEqual(o["left"], "ok", o)
            self.assertEqual(o["ring_faults"], 0, o)
            if r["house_kept_up"]:
                self.assertGreater(o["messages"], 0, o)        # it quoted
        lines = log.decode().strip().split("\n")
        self.assertEqual(json.loads(lines[0])["seed"], r["seed"])   # the log says the seed, now that it is over
        self.assertIn("result", json.loads(lines[-1]))
        self.assertEqual(os.listdir(WORK).count("lock"), 1)
        self.assertFalse([f for f in os.listdir(WORK) if f.startswith("log-")])    # nothing left behind

    def test_a_bot_that_does_not_compile_stops_the_match_before_it_starts(self):
        job = {"bots": [{"name": "good", "source": EXAMPLE}, {"name": "bad", "source": "nonsense"}], "ticks": 100}
        r, log = tool("match", json.dumps(job).encode(), *MODE)
        self.assertFalse(r["ok"])
        self.assertEqual([c["ok"] for c in r["compile"]], [True, False])
        self.assertEqual(log, b"")


if __name__ == "__main__":
    print("fence on this machine:", FENCE)
    unittest.main(verbosity=2)
