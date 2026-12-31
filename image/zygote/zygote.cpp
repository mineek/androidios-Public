// The zygote, without fork.
//
// A forked process cannot run machine code here: its memory is at other addresses
// than its parent's, and code that is signed cannot be moved. So this server starts
// blank processes with exec, ahead of time. Each of them runs the framework's own
// ZygoteInit, unchanged, up to where it waits for a command on its socket. That
// socket comes from here, and so does the one command it will get: to fork an app
// (or without being asked, the system server). Its fork() is the one below, which
// returns 0, and so it goes on as the child it was to make.
//
// Zygotes for WebView and for apps that want their own only differ in what they load
// beforehand, which nobody would share here. So they are more names for this server.
#define LOG_TAG "zygote"
#include <dlfcn.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <string>
#include <algorithm>
#include <vector>
#include <android-base/file.h>
#include <cutils/properties.h>
#include <utils/Log.h>
#include "zygote.h"

#define BLANK "ZYGOTE_BLANK"
static const char kSocket[] = "/dev/socket/zygote", kName[] = "zygote-blank-";
static bool g_blank;

bool zygote_becomes_child() {
    if (!getenv(BLANK)) return false;
    unsetenv(BLANK);
    return g_blank = true;
}

extern "C" __attribute__((visibility("default"))) pid_t fork() {
    // Only that of the framework's Zygote: before it, others may start programs.
    Dl_info who;
    if (g_blank && dladdr(__builtin_return_address(0), &who) && who.dli_fname && strstr(who.dli_fname, "/libandroid_runtime.so")) { g_blank = false; return 0; }
    static auto real = reinterpret_cast<pid_t (*)()>(dlsym(RTLD_NEXT, "fork"));
    return real();
}

// The overlays of the image: what idmap2 says about them when a process loads the framework. Android's
// zygote asks once; here every process would. The first one keeps the answer until the next boot.
namespace android::util {
struct ProcResult { int status; std::string out, err; };       // as in androidfw/PosixUtils.h
__attribute__((visibility("default"))) ProcResult ExecuteBinary(const std::vector<std::string>& argv) {
    static const auto real = reinterpret_cast<ProcResult (*)(const std::vector<std::string>&)>(dlsym(RTLD_NEXT,
        "_ZN7android4util13ExecuteBinaryERKNSt3__16vectorINS1_12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEENS6_IS8_EEEE"));
    if (!g_blank || argv.size() < 2 || argv[0] != "/system/bin/idmap2" || argv[1] != "create-multiple") return real(argv);
    std::string key;
    for (auto& a : argv) key += a + ' ';
    const std::string kept = "/dev/.idmaps-" + std::to_string(std::hash<std::string>()(key));
    std::string text;
    if (android::base::ReadFileToString(kept, &text)) return {0, text, ""};
    ProcResult r = real(argv);
    const std::string mine = kept + "." + std::to_string(getpid());
    if (r.status == 0 && android::base::WriteStringToFile(r.out, mine)) rename(mine.c_str(), kept.c_str());
    return r;
}
}

// The framework only knows the sockets that init makes.
extern "C" __attribute__((visibility("default"))) int getsockname(int fd, sockaddr* address, socklen_t* size) {
    const socklen_t room = *size;
    int r = syscall(__NR_getsockname, fd, address, size);
    auto* un = reinterpret_cast<sockaddr_un*>(address);
    if (!r && g_blank && room >= sizeof(sa_family_t) + sizeof kSocket && un->sun_family == AF_UNIX &&
        *size > sizeof(sa_family_t) + sizeof kName && !un->sun_path[0] && !memcmp(un->sun_path + 1, kName, sizeof kName - 1)) {
        memcpy(un->sun_path, kSocket, sizeof kSocket);
        *size = sizeof(sa_family_t) + sizeof kSocket;
    }
    return r;
}

namespace {

// ZygoteInit reads all there is, but only does one command before it waits for more.
// So each has to be answered before it gets the next.
struct Blank {
    pid_t pid; int socket;
    std::vector<std::string> commands = {};
    bool working = false;
    void go() {
        if (working || commands.empty() || socket < 0) return;
        TEMP_FAILURE_RETRY(write(socket, commands[0].data(), commands[0].size()));
        commands.erase(commands.begin());
        working = true;
    }
    void answered() {
        char buffer[4096];
        if (read(socket, buffer, sizeof buffer) <= 0) { close(socket); socket = -1; return; }
        working = false;
        go();
    }
};
struct Client { int fd; std::string in; };
struct Server { int fd; pid_t pid; };   // the process that stands for it, to be killed

std::vector<Blank> pool, busy;          // waiting for a command; having got it, still connected
std::vector<Client> clients;
std::vector<Server> servers;
std::vector<std::string> settings;      // commands that every process has to get
pid_t system_server = -1;
size_t wanted;                          // size of the pool
int unsolicited = -1;                   // tells the system server about deaths
volatile sig_atomic_t died;

// Each boot broadcast can start another VM with dozens of threads. Leave
// time for earlier receivers to finish and become reclaimable. Bound the
// wait because the system server may be waiting for our reply.
struct Resources {
    uint64_t available = UINT64_MAX;
    unsigned threads = 0;
    Resources() {
        struct sysinfo info = {};
        if (sysinfo(&info)) return;
        available = info.freeram * info.mem_unit;
        threads = info.procs;
    }
    bool keep_spare() const { return threads < 640 && available >= (1024ull << 20); }
    unsigned interval_ms() const {
        // The Mac's One UI image already exceeds the iPhone thread budget
        // before boot completes. Delaying each service by 1.75 s makes
        // SetupWizard time out waiting for its content providers.
        static const bool samsung = access("/vendor/etc/vintf/manifest/ios-samsung.xml", F_OK) == 0;
        if (samsung && available >= (1024ull << 20)) {
            if (threads >= 2400) return 1750;
            if (threads >= 2000) return 450;
            if (threads >= 1400) return 150;
            return threads >= 800 ? 75 : 0;
        }
        // Play services and the Play Store together can add over 80
        // threads after we have replied to both launches.
        if (threads >= 800 || available < (512ull << 20)) return 1750;
        if (threads >= 760 || available < (768ull << 20)) return 900;
        if (threads >= 704 || available < (1024ull << 20)) return 450;
        if (threads >= 640 || available < (1536ull << 20)) return 150;
        return 0;
    }
};
void pace_start(bool top_app) {
    static uint64_t last;
    auto now = [] {
        timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
    };
    // Do not make a tap wait for a boot broadcast. Count this launch
    // towards the interval for the next background app as well.
    // A cached process can finish exiting while we wait. Recheck and
    // release the queue early as soon as the pressure drops.
    while (!top_app) {
        const unsigned interval = Resources().interval_ms();
        const uint64_t elapsed = now() - last;
        if (elapsed >= interval) break;
        usleep(std::min<uint64_t>(interval - elapsed, 50) * 1000);
    }
    last = now();
}

// Starts a process that will run ZygoteInit.
Blank start(bool as_system_server) {
    static unsigned count;
    sockaddr_un a = {.sun_family = AF_UNIX};
    const int n = snprintf(a.sun_path + 1, sizeof a.sun_path - 1, "%s%d-%u", kName, getpid(), count++);
    const socklen_t size = sizeof(sa_family_t) + 1 + n;
    int listener = socket(AF_UNIX, SOCK_STREAM, 0), mine = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    // ZygoteInit takes commands from the system user only. This server lets nobody
    // else in, and passes them on as that user.
    syscall(__NR_setresuid, -1, 1000, -1);
    const bool ok = listener >= 0 && mine >= 0 && !bind(listener, reinterpret_cast<sockaddr*>(&a), size) && !listen(listener, 1) &&
        !connect(mine, reinterpret_cast<sockaddr*>(&a), size);
    const int error = errno;
    LOG_ALWAYS_FATAL_IF(syscall(__NR_setresuid, -1, 0, -1), "cannot be root again: %s", strerror(errno));
    LOG_ALWAYS_FATAL_IF(!ok, "no socket for a process: %s", strerror(error));

    std::vector<std::string> env;
    for (char** e = environ; *e; e++) if (strncmp(*e, "ANDROID_SOCKET_zygote=", 22)) env.push_back(*e);
    env.push_back("ANDROID_SOCKET_zygote=" + std::to_string(listener));
    env.push_back(BLANK "=1");
    std::vector<char*> envp;
    for (auto& e : env) envp.push_back(e.data());
    envp.push_back(nullptr);
    // The names of apps are written over the arguments, so these must not be short.
    // Each blank becomes exactly one app. There are no children to share
    // preloaded framework resources with. Keep system_server's usual setup.
    const char* argv[] = {"/system/bin/app_process64", "-Xzygote", "/system/bin", "--zygote",
        as_system_server ? "--start-system-server" : "--enable-lazy-preload",
        "--socket-name=zygote", "--socket-name=zygote", nullptr};
    pid_t pid = vfork();
    if (!pid) {
        const uint64_t none = 0;
        syscall(__NR_rt_sigprocmask, SIG_SETMASK, &none, nullptr, sizeof none);
        execve(argv[0], const_cast<char**>(argv), envp.data());
        _exit(127);
    }
    if (pid < 0) ALOGE("cannot start a process: %s", strerror(errno));
    close(listener);
    Blank b = {pid, mine};
    if (!as_system_server) b.commands = settings;
    b.go();
    return b;
}

void reply(int fd, const void* p, size_t n) { TEMP_FAILURE_RETRY(write(fd, p, n)); }
void reply(int fd, int32_t v) { v = htonl(v); reply(fd, &v, 4); }
void reply(int fd, const std::string& s) { reply(fd, s.size()); reply(fd, s.data(), s.size()); }

void child_zygote(int fd, const std::string& name) {
    sockaddr_un a = {.sun_family = AF_UNIX};
    if (name.empty() || name.size() >= sizeof a.sun_path) return reply(fd, -1);
    memcpy(a.sun_path + 1, name.data(), name.size());
    const int server = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (bind(server, reinterpret_cast<sockaddr*>(&a), sizeof(sa_family_t) + 1 + name.size()) || listen(server, 50)) {
        ALOGE("no socket %s: %s", name.c_str(), strerror(errno));
        close(server);
        return reply(fd, -1);
    }
    const char* argv[] = {"/system/bin/sleep", "infinity", nullptr};
    pid_t pid = vfork();
    if (!pid) {
        const uint64_t none = 0;
        syscall(__NR_rt_sigprocmask, SIG_SETMASK, &none, nullptr, sizeof none);
        execv(argv[0], const_cast<char**>(argv));
        _exit(127);
    }
    servers.push_back({server, pid});
    reply(fd, pid);
    const char wrapped = 0; reply(fd, &wrapped, 1);
}

void command(int fd, const std::string& text, const std::vector<std::string>& args) {
    auto is = [&](const char* s) { for (auto& a : args) if (!a.compare(0, strlen(s), s)) return true; return false; };
    if (is("--query-abi-list")) {
        char abis[PROP_VALUE_MAX]; property_get("ro.product.cpu.abilist64", abis, "arm64-v8a");
        return reply(fd, std::string(abis));
    }
    if (is("--get-pid")) return reply(fd, std::to_string(getpid()));
    if (is("--set-api-denylist-exemptions") || is("--hidden-api-")) {
        // The first two lines are the number of arguments and the name of the setting.
        auto name = [](const std::string& s) { return s.substr(0, s.find_first_of("=\n", s.find('\n') + 1)); };
        bool known = false;
        for (auto& s : settings) if (name(s) == name(text)) { s = text; known = true; }
        if (!known) settings.push_back(text);
        for (auto& b : pool) { b.commands.push_back(text); b.go(); }
        return reply(fd, 0);
    }
    if (is("--boot-completed") || is("--usap-pool-enabled=") || is("--preload-")) return reply(fd, 0);

    if (is("--start-child-zygote")) {
        std::string name;
        for (auto& a : args) if (!a.compare(0, 16, "--zygote-socket=")) name = a.substr(16);
        return child_zygote(fd, name);
    }

    pace_start(is("--is-top-app"));
    if (pool.empty()) pool.push_back(start(false));
    Blank b = pool.front(); pool.erase(pool.begin());
    b.commands.push_back(text);
    b.go();
    busy.push_back(b);
    for (auto& a : args) if (!a.compare(0, 12, "--nice-name=")) ALOGI("Process %d created for %s", b.pid, a.c_str() + 12);
    reply(fd, b.pid);
    const char wrapped = 0; reply(fd, &wrapped, 1);
}

// Takes the complete commands out of what has been received: a line with the
// number of arguments, and a line for each.
void parse(Client& c) {
    for (;;) {
        size_t at = c.in.find('\n');
        if (at == std::string::npos) return;
        const int n = atoi(c.in.c_str()); at++;
        std::vector<std::string> args;
        for (int i = 0; i < n; i++) {
            size_t end = c.in.find('\n', at);
            if (end == std::string::npos) return;
            args.push_back(c.in.substr(at, end - at)); at = end + 1;
        }
        const std::string text = c.in.substr(0, at);
        c.in.erase(0, at);
        command(c.fd, text, args);
    }
}

void reap() {
    int status;
    for (pid_t pid; (pid = waitpid(-1, &status, WNOHANG)) > 0;) {
        if (WIFSIGNALED(status)) ALOGI("Process %d exited due to signal %d (%s)", pid, WTERMSIG(status), strsignal(WTERMSIG(status)));
        else ALOGI("Process %d exited cleanly (%d)", pid, WEXITSTATUS(status));
        if (pid == system_server) {
            ALOGE("Exit zygote because system server (pid %d) has terminated", pid);
            kill(getpid(), SIGKILL);
        }
        for (size_t i = 0; i < pool.size(); i++) if (pool[i].pid == pid) {
            if (pool[i].socket >= 0) close(pool[i].socket);
            pool.erase(pool.begin() + i--);
            sleep(1);                   // it will probably happen again
        }
        for (size_t i = 0; i < servers.size(); i++) if (servers[i].pid == pid) { close(servers[i].fd); servers.erase(servers.begin() + i--); }
        struct { int32_t type; pid_t pid; uid_t uid; int status; } message = {1, pid, 0, status};
        sockaddr_un a = {.sun_family = AF_UNIX, .sun_path = "/data/system/unsolzygotesocket"};
        sendto(unsolicited, &message, sizeof message, MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&a), sizeof a);
    }
}

}  // namespace

int zygote_serve(bool start_system_server) {
    const char* env = getenv("ANDROID_SOCKET_zygote");
    LOG_ALWAYS_FATAL_IF(!env, "no socket from init");
    const int server = atoi(env);
    fcntl(server, F_SETFD, FD_CLOEXEC);
    listen(server, 50);
    unsolicited = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    signal(SIGPIPE, SIG_IGN); signal(SIGHUP, SIG_IGN);
    struct sigaction on_death = {.sa_handler = [](int) { died = 1; }};
    sigaction(SIGCHLD, &on_death, nullptr);
    sigset_t chld, none; sigemptyset(&none); sigemptyset(&chld); sigaddset(&chld, SIGCHLD);
    sigprocmask(SIG_BLOCK, &chld, nullptr);

    if (start_system_server) {
        Blank b = start(true);
        system_server = b.pid; busy.push_back(b);
        ALOGI("System server process %d has been created", b.pid);
    }
    for (;;) {
        if (died) { died = 0; reap(); }
        if (pool.size() < wanted && Resources().keep_spare()) pool.push_back(start(false));
        std::vector<pollfd> fds = {{server, POLLIN, 0}};
        for (auto& c : clients) fds.push_back({c.fd, POLLIN, 0});
        const size_t n = clients.size(), m = busy.size(), k = pool.size();
        for (auto& b : busy) fds.push_back({b.socket, POLLIN, 0});
        for (auto& b : pool) fds.push_back({b.socket, POLLIN, 0});
        const size_t first = fds.size();
        for (auto& s : servers) fds.push_back({s.fd, POLLIN, 0});
        if (ppoll(fds.data(), fds.size(), nullptr, &none) < 0) continue;
        char buffer[16384];
        std::vector<Blank> left;
        for (size_t i = 0; i < k; i++) if (fds[1 + n + m + i].revents) pool[i].answered();
        for (size_t i = 0; i < m; i++) {    // what they answer is known already
            if (fds[1 + n + i].revents) busy[i].answered();
            if (busy[i].socket >= 0) left.push_back(busy[i]);
        }
        busy = left;
        for (size_t i = 0; i < n; i++) if (fds[1 + i].revents) {
            ssize_t got = read(clients[i].fd, buffer, sizeof buffer);
            if (got > 0) { clients[i].in.append(buffer, got); parse(clients[i]); }
            else { close(clients[i].fd); clients[i].fd = -1; }
        }
        std::vector<Client> open;
        for (auto& c : clients) if (c.fd >= 0) open.push_back(std::move(c));
        clients = std::move(open);
        fds[0].fd = server; fds.erase(fds.begin() + 1, fds.begin() + first);
        for (auto& ready : fds) if (ready.revents) {
            int fd = accept4(ready.fd, nullptr, nullptr, SOCK_CLOEXEC);
            ucred peer = {}; socklen_t size = sizeof peer;
            if (fd >= 0 && (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) || peer.uid != 1000)) {
                ALOGE("only the system may connect, not user %d", peer.uid);
                close(fd); continue;
            }
            if (fd >= 0) clients.push_back({fd, ""});
            wanted = 1;                     // somebody is there now
        }
    }
}
