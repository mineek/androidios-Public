// Threads that open the same new file at once, as SQLite does: to read and write, creating it. None may fail.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { THREADS = 4, TIMES = 5000 };
static pthread_barrier_t start;
static _Atomic int failed;
static void *run(void *arg) {
    for (int i = 0; i < TIMES; i++) {
        char path[60]; snprintf(path, sizeof path, "%s/%d", (const char *) arg, i);
        pthread_barrier_wait(&start);
        const int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd < 0 && !failed++) printf("%s: %s\n", path, strerror(errno));
        if (fd >= 0) close(fd);
        if (pthread_barrier_wait(&start) == PTHREAD_BARRIER_SERIAL_THREAD) unlink(path);
    }
    return NULL;
}
int main(int argc, char **argv) {
    char dir[] = "/data/local/tmp/createXXXXXX", *in = argc > 1 ? argv[1] : dir;
    if (argc < 2 && !mkdtemp(dir)) { perror(dir); return 1; }
    pthread_t t[THREADS];
    pthread_barrier_init(&start, NULL, THREADS);
    for (int i = 0; i < THREADS; i++) pthread_create(&t[i], NULL, run, in);
    for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
    if (argc < 2) rmdir(dir);
    printf("create: %d of %d failed\n", failed, THREADS * TIMES);
    return failed != 0;
}
