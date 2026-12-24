"""Sandbox backends that host a strategy process behind the NDJSON protocol.

- SubprocessSandbox: DEV only (this macOS box). Best-effort rlimits + a per-step
  timeout. NOT a security boundary.
- GvisorSandbox: the deploy target — a locked-down gVisor (runsc) container with
  no network, read-only rootfs, dropped caps, and cgroup CPU/mem/pid limits.
"""
import functools
import json
import os
import select
import shutil
import subprocess
import sys
import tempfile


START_TIMEOUT_S = 30.0     # for a new sandbox to say hello (a container takes a moment)


def write_source(path, code):
    """Put a strategy's text where a sandbox will read it: as UTF-8, byte for
    byte, replacing whatever was there. The sandbox runs this text and nothing
    else, so it must be the text that was checked."""
    tmp = f"{path}.{os.getpid()}.tmp"
    with open(tmp, "wb") as f:
        f.write(code.encode("utf-8"))
    os.replace(tmp, path)


class SandboxProc:
    """One running strategy process. Line-based request/response over pipes."""

    def __init__(self, popen, step_timeout):
        self.p = popen
        self.step_timeout = step_timeout

    def expect_host(self, timeout=START_TIMEOUT_S):
        """Read the first line a new sandbox sends, before it has loaded any
        strategy code: which Python it runs. It must be this one. The upload
        check read the strategy with this Python's grammar, and the metered
        league only exists on a Python whose meter can be trusted
        (config.METERED_LEAGUE_OK), so a different Python in the sandbox would
        quietly undo both."""
        ready, _, _ = select.select([self.p.stdout], [], [], timeout)
        line = self.p.stdout.readline() if ready else ""
        try:
            got = tuple(json.loads(line)["host"]["python"])
        except Exception:
            self.kill()
            raise RuntimeError("the sandbox did not start") from None
        if got != tuple(sys.version_info[:2]):
            self.kill()
            raise RuntimeError(
                "the sandbox runs Python %s, the arena runs Python %d.%d: they must be the same"
                % (".".join(str(x) for x in got), *sys.version_info[:2]))
        return self

    def kill(self):
        try:
            self.p.kill()
            self.p.wait(timeout=2)
        except Exception:
            pass

    def send(self, msg):
        self.p.stdin.write(json.dumps(msg) + "\n")
        self.p.stdin.flush()

    def recv(self):
        ready, _, _ = select.select([self.p.stdout], [], [], self.step_timeout)
        if not ready:
            raise TimeoutError("strategy step timed out")
        line = self.p.stdout.readline()
        if line == "":
            raise RuntimeError("strategy process exited")
        return json.loads(line)

    def close(self):
        try:
            if self.p.stdin and not self.p.stdin.closed:
                self.p.stdin.close()
        except Exception:
            pass
        try:
            self.p.wait(timeout=2)
        except Exception:
            self.p.kill()
            try:
                self.p.wait(timeout=2)
            except Exception:
                pass


def _rlimit_preexec(cpu_seconds, mem_mb):
    import resource

    def apply():
        try:
            resource.setrlimit(resource.RLIMIT_CPU, (cpu_seconds, cpu_seconds))
        except Exception:
            pass
        # RLIMIT_AS can stop CPython from even starting on macOS; Linux only.
        if sys.platform.startswith("linux"):
            try:
                b = mem_mb * 1024 * 1024
                resource.setrlimit(resource.RLIMIT_AS, (b, b))
            except Exception:
                pass
        try:
            resource.setrlimit(resource.RLIMIT_FSIZE, (1 << 20, 1 << 20))
        except Exception:
            pass
    return apply


def _host_env():
    env = dict(os.environ)
    arena_src = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))  # arena/src
    env["PYTHONPATH"] = arena_src + os.pathsep + env.get("PYTHONPATH", "")
    return env


class SubprocessSandbox:
    name = "subprocess"

    def __init__(self, step_timeout=5.0, cpu_seconds=30, mem_mb=512, debug=False):
        self.step_timeout = step_timeout
        self.cpu_seconds = cpu_seconds
        self.mem_mb = mem_mb
        self.debug = debug

    def spawn(self, strategy_path):
        preexec = _rlimit_preexec(self.cpu_seconds, self.mem_mb) if os.name == "posix" else None
        p = subprocess.Popen(
            [sys.executable, "-u", "-m", "arena.host", os.path.abspath(strategy_path)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=None if self.debug else subprocess.DEVNULL,
            text=True, bufsize=1, cwd=tempfile.mkdtemp(prefix="tp_sbx_"),
            env=_host_env(), preexec_fn=preexec)
        return SandboxProc(p, self.step_timeout).expect_host()


@functools.lru_cache(maxsize=1)
def gvisor_available():
    """(ok, reason): is Docker reachable with the gVisor (runsc) runtime registered?"""
    if shutil.which("docker") is None:
        return False, "docker was not found on PATH"
    try:
        out = subprocess.run(["docker", "info", "--format", "{{json .Runtimes}}"],
                             capture_output=True, text=True, timeout=10)
    except Exception as e:
        return False, f"could not query docker ({e})"
    if out.returncode != 0:
        return False, "the docker daemon is not reachable"
    if "runsc" not in (out.stdout or ""):
        return False, "the 'runsc' (gVisor) runtime is not registered with docker"
    return True, "ok"


class GvisorSandbox:
    """Deploy backend: a hardened gVisor (runsc) container. Linux host only."""
    name = "gvisor"

    def __init__(self, image="tp-sandbox:latest", step_timeout=5.0,
                 cpus="1.0", mem_mb=512, pids=64):
        ok, why = gvisor_available()
        if not ok:
            # Fail closed: never silently fall back to the non-isolating subprocess
            # sandbox for untrusted code.
            raise RuntimeError(
                f"TP_SANDBOX=gvisor requested but the gVisor sandbox is unavailable: {why}. "
                "gVisor/runsc runs only on a Linux host with the runsc runtime installed. "
                "For local/dev use TP_SANDBOX=subprocess (not a security boundary).")
        self.image = image
        self.step_timeout = step_timeout
        self.cpus = cpus
        self.mem_mb = mem_mb
        self.pids = pids

    def spawn(self, strategy_path):
        cmd = [
            "docker", "run", "--rm", "-i",
            "--runtime=runsc",                      # gVisor
            "--network=none",
            "--read-only", "--tmpfs", "/tmp:size=16m,exec",
            "--cap-drop=ALL", "--security-opt=no-new-privileges",
            "--user=65534:65534",
            f"--cpus={self.cpus}", f"--memory={self.mem_mb}m", f"--pids-limit={self.pids}",
            "-v", f"{os.path.abspath(strategy_path)}:/strategy.py:ro",
            self.image, "python", "-u", "-m", "arena.host", "/strategy.py",
        ]
        p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.DEVNULL, text=True, bufsize=1)
        return SandboxProc(p, self.step_timeout).expect_host()


def get_sandbox(backend=None, **kw):
    backend = backend or os.environ.get("TP_SANDBOX", "subprocess")
    if backend == "gvisor":
        return GvisorSandbox(**kw)
    return SubprocessSandbox(**kw)
