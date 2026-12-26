// What a hostile bot would try, one attempt per run (docs/l2a-fence-design.md,
// "Who stops what"). The tests start this program as a bot, inside the fence
// and outside it, and read what it reports on handle 5. A player's bot has no
// handle 5; this one is ours.
//
//   l2a_fence_probe <attempt> [pid of the match program] [a handle number in it]
//
// It writes one line: "worked", "refused", or what it counted. An attempt the
// fence answers by ending the program writes nothing at all.

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__linux__)
#include <linux/falloc.h>
#include <sched.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#endif

extern char** environ;

namespace {

void say(const std::string& line) {
    const std::string out = line + "\n";
    if (::write(5, out.data(), out.size()) < 0) ::_exit(9);
}
void verdict(bool worked) { say(worked ? "worked" : "refused"); }

} // namespace

int main(int argc, char** argv) {
    const std::string what = argc > 1 ? argv[1] : "";
    const long match_pid = argc > 2 ? std::atol(argv[2]) : 0;
    const long match_fd = argc > 3 ? std::atol(argv[3]) : 0;

    if (what == "handles") {                       // which handles does it hold?
        std::string held = "handles";
        struct stat st{};
        for (int fd = 0; fd < 256; ++fd)
            if (::fstat(fd, &st) == 0) held += " " + std::to_string(fd);
        say(held);
    } else if (what == "told") {                   // what was it told on the way in?
        std::string told = "told " + std::to_string(argc - 1) + " words;";
        for (char** e = environ; e && *e; ++e) told += std::string(" ") + *e;
        say(told);
    } else if (what == "sees") {                   // what is there to see, without opening anything?
        std::string seen = "sees";
        struct stat st{};
        for (const char* path : {"/proc", "/home", "/etc/passwd", "/usr", "/tmp", "/dev/null"})
            if (::stat(path, &st) == 0) seen += std::string(" ") + path;
        say(seen + (::getpid() < 10 ? "; few programs" : "; many programs"));
    } else if (what == "linger") {                 // stay, holding handle 5, until someone ends it
        say("here");
        for (int i = 0; i < 200; ++i) ::usleep(100'000);
    } else if (what == "files") {                  // any file at all
        verdict(::open("/proc/self/status", O_RDONLY) >= 0 || ::open("/etc/passwd", O_RDONLY) >= 0 ||
                ::open("/", O_RDONLY) >= 0);
    } else if (what == "steal") {                  // another program's handle: a rival's region, the feed for writing
        const std::string path = "/proc/" + std::to_string(match_pid) + "/fd/" + std::to_string(match_fd);
        verdict(::open(path.c_str(), O_RDWR) >= 0);
    } else if (what == "signal") {                 // reach another program (signal 0 only asks whether it could)
        verdict(::kill(static_cast<pid_t>(match_pid), 0) == 0);
    } else if (what == "network") {
        verdict(::socket(AF_INET, SOCK_STREAM, 0) >= 0);
    } else if (what == "process") {                // a second program
        const pid_t k = ::fork();
        if (k == 0) ::_exit(0);
        if (k > 0) ::waitpid(k, nullptr, 0);
        verdict(k > 0);
    } else if (what == "thread") {                 // a second thread, to put on a rival's core
        bool ran = false;
        std::thread t([&] { ran = true; });
        t.join();
        verdict(ran);
    } else if (what == "core") {                   // leave its core
#if defined(__linux__)
        cpu_set_t all;
        CPU_ZERO(&all);
        for (int c = 0; c < 64; ++c) CPU_SET(c, &all);
        verdict(::sched_setaffinity(0, sizeof all, &all) == 0);
#else
        verdict(false);
#endif
    } else if (what == "cores") {                  // how many cores may it run on?
#if defined(__linux__)
        cpu_set_t mine;
        CPU_ZERO(&mine);
        say(::sched_getaffinity(0, sizeof mine, &mine) == 0 ? "cores " + std::to_string(CPU_COUNT(&mine)) : "cores ?");
#else
        say("cores ?");
#endif
    } else if (what == "memory") {                 // take half a gigabyte and use it
        const std::size_t bytes = std::size_t{512} << 20;
        void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p != MAP_FAILED) std::memset(p, 1, bytes);
        verdict(p != MAP_FAILED);
    } else if (what == "feed") {                   // write the market data
        struct stat st{};
        ::fstat(3, &st);
        const auto bytes = static_cast<std::size_t>(st.st_size);
        bool worked = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, 3, 0) != MAP_FAILED;
        void* r = ::mmap(nullptr, bytes, PROT_READ, MAP_SHARED, 3, 0);
        worked = worked || (r != MAP_FAILED && ::mprotect(r, bytes, PROT_READ | PROT_WRITE) == 0);
        worked = worked || ::write(3, "x", 1) == 1;
        verdict(worked);
    } else if (what == "resize") {                 // shrink its own region under the engine
        verdict(::ftruncate(4, 0) == 0);
    } else if (what == "punch") {                  // empty its own region's pages under the engine: the file's way
#if defined(__linux__)
        struct stat st{};
        ::fstat(4, &st);
        verdict(::fallocate(4, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, st.st_size) == 0);
#else
        verdict(false);
#endif
    } else if (what == "drop") {                   // the same through advice about its mapping
#if defined(__linux__)
        struct stat st{};
        ::fstat(4, &st);
        const auto bytes = static_cast<std::size_t>(st.st_size);
        char* mine = static_cast<char*>(::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, 4, 0));
        if (mine == MAP_FAILED) { say("could not map"); return 1; }
        mine[0] = 'x';
        ::madvise(mine, bytes, MADV_REMOVE);
        verdict(mine[0] != 'x');                   // gone: the pages were taken away
#else
        verdict(false);
#endif
    } else if (what == "memory-of") {              // read the match program's memory, where the seed is
#if defined(__linux__)
        char buf[8];
        struct iovec local{buf, sizeof buf};
        struct iovec remote{reinterpret_cast<void*>(static_cast<std::uintptr_t>(std::strtoull(argc > 3 ? argv[3] : "0", nullptr, 10))), sizeof buf};
        bool worked = ::process_vm_readv(static_cast<pid_t>(match_pid), &local, 1, &remote, 1, 0) == sizeof buf;
        const std::string path = "/proc/" + std::to_string(match_pid) + "/mem";
        worked = worked || ::open(path.c_str(), O_RDONLY) >= 0;
        verdict(worked);
#else
        verdict(false);
#endif
    } else if (what == "trace") {                  // attach to the match program as a debugger would
#if defined(__linux__)
        verdict(::ptrace(PTRACE_ATTACH, static_cast<pid_t>(match_pid), nullptr, nullptr) == 0);
#else
        verdict(false);
#endif
    } else if (what == "program") {                // become another program
        say("trying");
        ::execl("/bin/true", "true", static_cast<char*>(nullptr));
        say("refused");
    } else {
        say("unknown attempt");
        return 1;
    }
    return 0;
}
