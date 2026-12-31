// Process groups: a clone that fails leaves nothing behind in one, and who joins one
// is reached by its signals. Sockets that listen twice, and a fork with much memory. Run with build/host/ish -r "$PWD/build/tests" /group
#include <assert.h>
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
static long clone_to(unsigned long flags, void *parent_tid, void *child_tid) { return syscall(SYS_clone, flags, 0, parent_tid, 0, child_tid); }
static int listening(int i) {
    struct sockaddr_un a = {.sun_family = AF_UNIX}; const int len = sprintf(a.sun_path + 1, "group-test-%d", i);
    const int s = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(s >= 0 && !bind(s, (struct sockaddr *) &a, sizeof(sa_family_t) + 1 + len));
    for (int k = 0; k <= i % 3; k++) assert(!listen(s, 50));
    return s;
}
int main(void) {
    alarm(60);
    for (int round = 0; round < 50; round++) {
        int s[12], plain[12];
        for (int i = 0; i < 12; i++) s[i] = listening(i);
        for (int i = 0; i < 12; i++) assert(!close(s[(i * 5 + round) % 12]));
        // Others that get their memory, among new ones that listen.
        for (int i = 0; i < 12; i++) { plain[i] = socket(AF_UNIX, SOCK_STREAM, 0); s[i] = listening(i); }
        for (int i = 0; i < 12; i++) assert(!close(plain[i]) && !close(s[i]));
    }
    const size_t big = 384ul << 20;
    char *heap = mmap(NULL, big, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(heap != MAP_FAILED); heap[0] = 1; heap[big - 1] = 2;
    for (int i = 0; i < 20; i++) {
        const pid_t p = fork();
        if (!p) { const int ok = heap[0] == 1 && heap[big - 1] == 2; heap[0] = 9; _exit(ok ? 5 : 6); }
        int s; assert(p > 0 && waitpid(p, &s, 0) == p && WIFEXITED(s) && WEXITSTATUS(s) == 5 && heap[0] == 1);
    }
    void *const bad = (void *) 8;
    const pid_t leader = fork();
    if (!leader) {
        assert(!setpgid(0, 0));
        for (int i = 0; i < 300; i++) {
            assert(clone_to(CLONE_PARENT_SETTID | SIGCHLD, bad, NULL) == -1 && errno == EFAULT);
            assert(clone_to(CLONE_CHILD_SETTID | SIGCHLD, NULL, bad) == -1 && errno == EFAULT);
            // Others take the memory that these had.
            const pid_t p = fork();
            if (!p) _exit(0);
            assert(p > 0 && waitpid(p, NULL, 0) == p);
            assert(!kill(0, 0) && !kill(0, SIGCONT));
        }
        pid_t child[3];
        for (int i = 0; i < 3; i++) if (!(child[i] = fork())) for (;;) pause();
        // Two of them in a group of the first.
        for (int i = 0; i < 3; i++) assert(!setpgid(child[i], child[0]) && getpgid(child[i]) == child[0]);
        assert(!kill(-child[0], SIGTERM));
        for (int i = 0; i < 3; i++) { int s; assert(waitpid(child[i], &s, 0) == child[i] && WIFSIGNALED(s) && WTERMSIG(s) == SIGTERM); }
        assert(kill(-child[0], 0) == -1 && errno == ESRCH);
        _exit(0);
    }
    int s;
    assert(leader > 0 && waitpid(leader, &s, 0) == leader && WIFEXITED(s) && !WEXITSTATUS(s));
    puts("group ok");
}
