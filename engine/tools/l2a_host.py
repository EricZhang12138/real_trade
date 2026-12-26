#!/usr/bin/env python3
"""The L2a league's hands on the machine that plays the matches.

    l2a_host.py build [--no-fence]    a bot's source on stdin -> one line of JSON
    l2a_host.py match [--no-fence]    a job (JSON) on stdin   -> one line of JSON, then the match log
    l2a_host.py fence                 can this machine fence a compile and a bot? -> one line of JSON

What a player hands in is C++ source: one file that defines `class Bot`. It is
compiled here with our own main (apps/l2a_bot_main.cpp), one compiler and one
set of flags, and the result is a program that is started inside the fence
(docs/l2a-fence-design.md).

The compile runs inside a fence of its own (docs/l2a-league-design.md): the
compiler sees the toolchain, our headers and the one source file, nothing
else; it has no network; and it is stopped after a fixed time, and held to a
fixed amount of memory and of output. --no-fence is for our own bots on a machine that
has no fence (the Mac): never for code from someone else.

Needs only Python's standard library, and runs on 3.8 or newer.
"""
import fcntl
import hashlib
import json
import os
import pathlib
import resource
import shutil
import signal
import subprocess
import sys
import tempfile

ENGINE = pathlib.Path(__file__).resolve().parents[1]
BUILD = pathlib.Path(os.environ.get("TP_L2A_BUILD", ENGINE / "build"))      # where l2a_match was built
WORK = pathlib.Path(os.environ.get("TP_L2A_WORK", ENGINE / "l2a_work"))     # built bots, and the lock
BWRAP = "/usr/bin/bwrap"

MAX_SOURCE = 256 * 1024                       # bytes of source
COMPILE_SECONDS = int(os.environ.get("TP_L2A_COMPILE_SECONDS", "60"))
COMPILE_MEMORY = 3 << 30                      # address space of each compiler process
COMPILE_OUTPUT = 64 << 20                     # the largest file the compile may write
MAX_BOTS = int(os.environ.get("TP_L2A_MAX_BOTS", "500"))    # built bots kept; the ones unused longest go first
FLAGS = ["-std=c++20", "-O2", '-DTP_BOT_SOURCE="bot.cpp"', "-o", "bot", "main.cpp"]
RECIPE = "1"                                  # change it when the flags or our main change: every bot is built again


def _limits():
    # In the child, before the compiler starts. The Mac refuses some of these;
    # there the compile is of our own code only. On Linux a test checks each.
    for what, most in ((resource.RLIMIT_AS, COMPILE_MEMORY), (resource.RLIMIT_FSIZE, COMPILE_OUTPUT),
                       (resource.RLIMIT_CPU, COMPILE_SECONDS), (resource.RLIMIT_CORE, 0)):
        try:
            resource.setrlimit(what, (most, most))
        except (ValueError, OSError):
            pass


def fence_here():
    """Can this machine build the fence at all: bubblewrap, and leave to use it?"""
    if not os.access(BWRAP, os.X_OK):
        return False
    try:
        return subprocess.run([BWRAP, "--unshare-all", "--die-with-parent"] + _toolchain_view() + ["/usr/bin/true"],
                              stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                              timeout=20).returncode == 0
    except (OSError, subprocess.TimeoutExpired):
        return False


def _toolchain_view():
    """bubblewrap arguments for a read-only view of the compiler and nothing else.
    Of /usr only where a compiler, its headers and its libraries live: a player
    can read whatever is in view (name a file in an #include and its text comes
    back in the error). Nothing of ours may be kept in these four folders."""
    args = []
    for d in ("/usr/bin", "/usr/lib", "/usr/include", "/usr/libexec"):
        if os.path.isdir(d):
            args += ["--ro-bind", d, d]
    for d in ("/lib", "/lib64", "/bin", "/sbin"):
        if os.path.islink(d):
            args += ["--symlink", os.readlink(d), d]
        elif os.path.isdir(d):
            args += ["--ro-bind", d, d]
    return args


def build(source, fence):
    """(ok, message, path of the bot program or None). `source` is bytes."""
    if len(source) > MAX_SOURCE:
        return False, "the source is longer than %d bytes" % MAX_SOURCE, None
    try:
        text = source.decode("utf-8")
    except UnicodeDecodeError:
        return False, "the source is not UTF-8 text", None
    if "\0" in text:
        return False, "the source is not text", None
    key = hashlib.sha256(("%s\0%s\0" % (RECIPE, "fence" if fence else "plain")).encode() + source).hexdigest()[:32]
    bots = WORK / "bots"
    bots.mkdir(parents=True, exist_ok=True)
    home = bots / key
    if (home / "bot").is_file():
        os.utime(str(home))                            # in use: not the next to be thrown away
        return True, "ok", str(home / "bot")           # the same text, built before

    tmp = pathlib.Path(tempfile.mkdtemp(dir=str(bots), prefix="building-"))
    try:
        (tmp / "bot.cpp").write_text(text, encoding="utf-8")
        shutil.copy(str(ENGINE / "apps" / "l2a_bot_main.cpp"), str(tmp / "main.cpp"))
        if fence:
            if not fence_here():
                return False, "this machine has no fence to compile in", None
            cmd = ([BWRAP, "--unshare-all", "--die-with-parent", "--new-session", "--clearenv",
                    "--setenv", "PATH", "/usr/bin"]
                   + _toolchain_view()
                   + ["--ro-bind", str(ENGINE / "include"), "/sdk", "--bind", str(tmp), "/work",
                      "--tmpfs", "/tmp", "--chdir", "/work",
                      "/usr/bin/g++", "-static", "-I", "/sdk"] + FLAGS)
            cwd = "/"
        else:
            cmd = [os.environ.get("CXX", "c++"), "-I", str(ENGINE / "include")] + FLAGS
            cwd = str(tmp)
        proc = subprocess.Popen(cmd, cwd=cwd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, preexec_fn=_limits, start_new_session=True)
        try:
            out, _ = proc.communicate(timeout=COMPILE_SECONDS)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)         # ours: started three lines up
            proc.communicate()
            return False, "the compile took longer than %d seconds and was stopped" % COMPILE_SECONDS, None
        said = out.decode("utf-8", "replace").replace("/work/", "")[:4000]
        made = tmp / "bot"
        if proc.returncode != 0 or not made.is_file() or made.is_symlink():
            return False, "it does not compile:\n" + (said or "(the compiler said nothing; it may have run out of memory)"), None
        os.chmod(str(made), 0o555)
        try:
            os.rename(str(tmp), str(home))
        except OSError:
            pass                                        # someone built the same text meanwhile
        # A player can hand in any number of different files. Keep the built
        # bots that were used last; one thrown away is built again when needed.
        kept = sorted((d for d in bots.iterdir() if (d / "bot").is_file()), key=lambda d: d.stat().st_mtime)
        for old in kept[:max(0, len(kept) - MAX_BOTS)]:
            shutil.rmtree(str(old), ignore_errors=True)
        return (home / "bot").is_file(), "ok", str(home / "bot")
    finally:
        shutil.rmtree(str(tmp), ignore_errors=True)


def match(job, fence):
    """Runs one match. Returns (result dict, path of the log or None)."""
    bots, compiled = [], []
    for b in job["bots"]:
        ok, said, path = build(b["source"].encode("utf-8"), fence)
        compiled.append({"name": b["name"], "ok": ok, "said": said})
        bots.append((b["name"], path))
    if not all(c["ok"] for c in compiled):
        return {"ok": False, "error": "a bot did not compile", "compile": compiled}, None

    fd, log = tempfile.mkstemp(dir=str(WORK), prefix="log-", suffix=".jsonl")
    os.close(fd)
    cmd = [str(BUILD / "l2a_match"), "--log", log]
    for name, path in bots:
        cmd += ["--bot", "%s=%s" % (name.replace("=", "_"), path)]
    for key in ("ticks", "interval_ns", "data_level", "max_msgs_per_sec", "watch_core", "match_core",
                "bot_memory_mb", "join_ms"):
        if job.get(key) is not None:
            cmd += ["--" + key.replace("_", "-"), str(int(job[key]))]
    if job.get("bot_cores"):
        cmd += ["--bot-cores", ",".join(str(int(c)) for c in job["bot_cores"])]
    if not fence:
        cmd.append("--no-fence")
    seconds = int(job.get("ticks", 20000)) * int(job.get("interval_ns", 1000000)) / 1e9
    try:
        proc = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              timeout=seconds + 120)
        line = proc.stdout.decode("utf-8", "replace").strip().splitlines()
        result = json.loads(line[-1]) if line else {"ok": False, "error": "the match program said nothing: "
                                                    + proc.stderr.decode("utf-8", "replace")[-300:]}
    except subprocess.TimeoutExpired:
        result = {"ok": False, "error": "the match did not end in time"}
    except ValueError:
        result = {"ok": False, "error": "the match program's answer could not be read"}
    result["compile"] = compiled
    return result, log


def main(argv):
    fence = "--no-fence" not in argv
    what = argv[1] if len(argv) > 1 else ""
    if what in ("build", "match"):
        # One thing at a time on this machine: a match is never played while a
        # compile, or another match, has the processor.
        WORK.mkdir(parents=True, exist_ok=True)
        lock = open(str(WORK / "lock"), "w")
        fcntl.flock(lock, fcntl.LOCK_EX)
    if what == "build":
        ok, said, _path = build(sys.stdin.buffer.read(MAX_SOURCE + 1), fence)
        print(json.dumps({"ok": ok, "said": said, "fenced": fence}))
        return 0 if ok else 1
    if what == "match":
        result, log = match(json.load(sys.stdin), fence)
        print(json.dumps(result))
        sys.stdout.flush()
        if log:
            try:
                if result.get("ok"):
                    with open(log, "rb") as f:
                        shutil.copyfileobj(f, sys.stdout.buffer)
            finally:
                os.unlink(log)
        return 0 if result.get("ok") else 1
    if what == "fence":
        here = fence_here()
        print(json.dumps({"fence": here}))
        return 0
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
