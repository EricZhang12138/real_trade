#include "tp/l2a_launch.hpp"

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>

#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__linux__)
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif

namespace tp {

namespace {

#if defined(__linux__) && (defined(__aarch64__) || defined(__x86_64__))
#define TP_HAVE_FENCE 1
constexpr const char* kBwrap = "/usr/bin/bwrap";
#if defined(__aarch64__)
constexpr std::uint32_t kArch = AUDIT_ARCH_AARCH64;
#else
constexpr std::uint32_t kArch = AUDIT_ARCH_X86_64;
#endif

// The system calls a fenced bot may make (docs/l2a-fence-design.md, D-F12).
// Found by running our own statically linked bots: what the C library does
// before main and at exit, memory, sleeping, and reading and writing the
// handles it already holds. Everything else ends the bot on the spot.
constexpr int kAllowed[] = {
    // leaving
    SYS_exit, SYS_exit_group,
    // the handles it was given (it can open no others)
    SYS_read, SYS_write, SYS_close, SYS_fstat, SYS_newfstatat, SYS_lseek,
    // memory
    SYS_brk, SYS_mmap, SYS_munmap, SYS_mprotect, SYS_mremap,
    // waiting
    SYS_futex, SYS_nanosleep, SYS_clock_nanosleep, SYS_sched_yield,
    // the clock, where it is not a plain read of a CPU register
    SYS_clock_gettime, SYS_gettimeofday,
    // what the C library does while it starts, and when the program aborts
    SYS_set_tid_address, SYS_set_robust_list, SYS_rseq, SYS_getrandom,
    SYS_rt_sigaction, SYS_rt_sigprocmask, SYS_rt_sigreturn, SYS_sigaltstack,
    SYS_getpid, SYS_gettid, SYS_sched_getaffinity, SYS_uname,
    // bubblewrap's own keeper inside the fence, which wears the same list, waits for the bot with this
    SYS_wait4,
    // bubblewrap puts the list on and then starts the bot: that start is this call.
    // Afterwards the only file in view is the bot itself.
    SYS_execve,
#if defined(__x86_64__)
    SYS_arch_prctl,
#endif
};

// The list as the kernel wants it: a small program run on every system call.
std::vector<sock_filter> bot_filter() {
    std::vector<sock_filter> f;
    const auto stmt = [&](std::uint16_t code, std::uint32_t k) { f.push_back(BPF_STMT(code, k)); };
    const auto jeq = [&](std::uint32_t k, std::uint8_t jt, std::uint8_t jf) {
        f.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, k, jt, jf));
    };
    constexpr std::uint16_t kLoad = BPF_LD | BPF_W | BPF_ABS, kRet = BPF_RET | BPF_K;
    stmt(kLoad, offsetof(seccomp_data, arch));
    jeq(kArch, 1, 0);
    stmt(kRet, SECCOMP_RET_KILL_PROCESS);
    stmt(kLoad, offsetof(seccomp_data, nr));
    for (const int nr : kAllowed) {
        jeq(static_cast<std::uint32_t>(nr), 0, 1);
        stmt(kRet, SECCOMP_RET_ALLOW);
    }
    // Two questions the C library asks, answered "no" instead of ending the
    // bot: "is this a terminal?" before a first print, and "where is my own
    // file?" while it starts.
    jeq(SYS_ioctl, 0, 1);
    stmt(kRet, SECCOMP_RET_ERRNO | ENOTTY);
    jeq(SYS_readlinkat, 0, 1);
    stmt(kRet, SECCOMP_RET_ERRNO | ENOENT);
    // Advice about memory, which the C library gives when it frees a big block:
    // answered "done", and nothing is done. One kind of advice empties pages of
    // a shared region, and then the engine's next look at them has to wait for
    // the kernel (the review of step 1). The other call that does that,
    // fallocate, is not on the list at all.
    jeq(SYS_madvise, 0, 1);
    stmt(kRet, SECCOMP_RET_ERRNO | 0);
    // Reading a limit, which the C library does while it starts. Setting one: no.
    jeq(SYS_prlimit64, 0, 5);
    stmt(kLoad, offsetof(seccomp_data, args[2]));          // the new limit: a null pointer when only reading
    jeq(0, 0, 3);
    stmt(kLoad, offsetof(seccomp_data, args[2]) + 4);
    jeq(0, 0, 1);
    stmt(kRet, SECCOMP_RET_ALLOW);
    stmt(kRet, SECCOMP_RET_KILL_PROCESS);
    return f;
}

// The list in a handle, as bubblewrap reads it (`--seccomp`).
int filter_handle() {
    const std::vector<sock_filter> f = bot_filter();
    const int fd = ::memfd_create("tp_bot_filter", MFD_CLOEXEC);
    if (fd < 0) return -1;
    const std::size_t bytes = f.size() * sizeof(sock_filter);
    if (::write(fd, f.data(), bytes) != static_cast<ssize_t>(bytes) || ::lseek(fd, 0, SEEK_SET) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}
#endif

// In the child: make `from[i]` handle number `to[i]`, and close every other
// handle above the three standard ones. Sources may sit on a target's number,
// so they are first moved out of the way.
bool arrange_handles(const std::vector<int>& from, const std::vector<int>& to) {
    std::vector<int> parked;
    int top = 2;
    for (const int t : to) top = t > top ? t : top;
    for (const int fd : from) {
        const int p = ::fcntl(fd, F_DUPFD, top + 1 + 64);
        if (p < 0) return false;
        parked.push_back(p);
    }
    for (std::size_t i = 0; i < to.size(); ++i)
        if (::dup2(parked[i], to[i]) != to[i]) return false;        // dup2 leaves close-on-exec off
    for (int fd = 3; fd < 4096; ++fd) {
        bool keep = false;
        for (const int t : to) keep = keep || fd == t;
        if (!keep) ::close(fd);
    }
    return true;
}

} // namespace

std::vector<int> l2a_fence_allowed_calls() {
#ifdef TP_HAVE_FENCE
    return std::vector<int>(std::begin(kAllowed), std::end(kAllowed));
#else
    return {};
#endif
}

bool l2a_fence_available() {
#ifdef TP_HAVE_FENCE
    static const bool ok = [] {
        if (::access(kBwrap, X_OK) != 0) return false;
        const pid_t k = ::fork();
        if (k < 0) return false;
        if (k == 0) {
            const int null = ::open("/dev/null", O_RDWR);
            ::dup2(null, 1);
            ::dup2(null, 2);
            char* const envp[] = {nullptr};
            ::execle(kBwrap, kBwrap, "--unshare-all", "--die-with-parent", "--ro-bind", "/", "/", "/bin/true",
                     static_cast<char*>(nullptr), envp);
            ::_exit(127);
        }
        int st = 0;
        ::waitpid(k, &st, 0);
        return WIFEXITED(st) && WEXITSTATUS(st) == 0;
    }();
    return ok;
#else
    return false;
#endif
}

void l2a_hide_this_program() {
#if defined(__linux__)
    ::prctl(PR_SET_DUMPABLE, 0);
#endif
}

pid_t l2a_launch(const L2aLaunch& how) {
    if (how.fence && !l2a_fence_available()) return -1;
    char program[PATH_MAX];                        // the whole path: bubblewrap is not started where we are
    if (::realpath(how.program.c_str(), program) == nullptr) return -1;
    struct stat feed{}, own{};
    if (::fstat(how.handles.feed, &feed) != 0 || ::fstat(how.handles.own, &own) != 0) return -1;
    int filter = -1;
#ifdef TP_HAVE_FENCE
    if (how.fence && (filter = filter_handle()) < 0) return -1;
#endif
    const pid_t child = ::fork();
    if (child != 0) {
        if (filter >= 0) ::close(filter);
        return child;
    }

    // ---- the child: everything from here to exec is ours ----
#if defined(__linux__)
    ::prctl(PR_SET_PDEATHSIG, SIGKILL);            // never outlive the match program
    if (how.core >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(how.core, &set);
        if (::sched_setaffinity(0, sizeof set, &set) != 0) ::_exit(126);
    }
#endif
    std::vector<int> from = {how.handles.feed, how.handles.own}, to = {kBotFeedFd, kBotOwnFd};
    if (how.extra >= 0) { from.push_back(how.extra); to.push_back(kBotExtraFd); }
    constexpr int kFilterFd = 6;
    if (filter >= 0) { from.push_back(filter); to.push_back(kFilterFd); }
    const int null = ::open("/dev/null", O_RDWR);
    if (null < 0 || ::dup2(null, 0) < 0 || ::dup2(null, 1) < 0 || ::dup2(null, 2) < 0) ::_exit(126);
    if (!arrange_handles(from, to)) ::_exit(126);

    if (how.memory_bytes > 0) {
        // Address space: the two regions it maps, and this much for itself.
        const rlim_t cap = static_cast<rlim_t>(feed.st_size) + static_cast<rlim_t>(own.st_size) + how.memory_bytes;
        const struct rlimit as{cap, cap};
        if (::setrlimit(RLIMIT_AS, &as) != 0) ::_exit(126);
    }
    const struct rlimit none{0, 0};
    ::setrlimit(RLIMIT_CORE, &none);

    std::vector<std::string> words;
    if (how.fence) {
#ifdef TP_HAVE_FENCE
        words = {kBwrap, "--unshare-all", "--die-with-parent", "--new-session",
                 "--ro-bind", program, "/bot", "--seccomp", std::to_string(kFilterFd), "--", "/bot"};
#endif
    } else {
        words = {program};
    }
    for (const std::string& a : how.args) words.push_back(a);
    std::vector<char*> argv;
    for (std::string& w : words) argv.push_back(w.data());
    argv.push_back(nullptr);
    char* const envp[] = {nullptr};                // nothing of our environment goes with it
    ::execve(argv[0], argv.data(), envp);
    ::_exit(127);
}

} // namespace tp
