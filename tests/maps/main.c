// /proc/self/maps read in pieces while it changes, and faults that are blocked.
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static atomic_bool done;
static void *churn(void *arg) {
    (void) arg;
    while (!done) {
        void *p[40];
        // Every other one with other rights, so that each is a line of its own.
        for (int i = 0; i < 40; i++) p[i] = mmap(NULL, 65536, i & 1 ? PROT_READ : PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        for (int i = 0; i < 40; i++) munmap(p[i], 65536);
    }
    return NULL;
}
static int check(char *text) {
    int bad = 0;
    unsigned long last = 0;
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        unsigned long from, to, offset, inode;
        unsigned major, minor;
        char rights[8];
        if (sscanf(line, "%lx-%lx %4s %lx %x:%x %lu", &from, &to, rights, &offset, &major, &minor, &inode) != 7 || strlen(rights) != 4 || from < last || to <= from) bad++;
        else last = to;
    }
    return bad;
}
int main(void) {
    static char text[1 << 20];
    pthread_t thread;
    pthread_create(&thread, NULL, churn, NULL);
    int bad = 0;
    for (int i = 0; i < 300; i++) {
        const int fd = open("/proc/self/maps", O_RDONLY);
        size_t size = 0;
        ssize_t n;
        while ((n = read(fd, text + size, 512)) > 0) size += n;
        close(fd);
        text[size] = 0;
        bad += check(text) != 0;
    }
    done = true;
    pthread_join(thread, NULL);
    printf("maps: %d of 300 readings broken\n", bad);

    const pid_t child = fork();
    if (!child) {
        sigset_t set; sigemptyset(&set); sigaddset(&set, SIGSEGV); sigprocmask(SIG_BLOCK, &set, NULL);
        *(volatile int *) 8 = 1;
        _exit(0);
    }
    int status = 0, ended = 0;
    for (int i = 0; i < 30 && !(ended = waitpid(child, &status, WNOHANG)); i++) usleep(100000);
    if (!ended) { kill(child, SIGKILL); waitpid(child, NULL, 0); }
    const int killed = ended && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV;
    printf("blocked fault: %s\n", killed ? "ends the program" : ended ? "wrong end" : "goes on forever");
    puts(!bad && killed ? "ok" : "FAILED");
    return bad || !killed;
}
