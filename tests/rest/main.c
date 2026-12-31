// Threads that rest without a host thread. Run with
// LX_REST=0 LX_PACKS=<packs> build/host/ish -r "$PWD/build/tests" /rest
#include <assert.h>
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define N 200
static int events[N]; static atomic_int woken, interrupted, handled; static __thread int mine;
static void handler(int s) { (void) s; handled++; }
static void *wait_long(void *p) {
    const int i = (int) (long) p; mine = i;
    const int nice = i % 3 * 5;
    assert(!setpriority(PRIO_PROCESS, gettid(), nice));
    int ep = epoll_create1(0); struct epoll_event e = {.events = EPOLLIN, .data.u32 = i};
    assert(!epoll_ctl(ep, EPOLL_CTL_ADD, events[i], &e));
    for (int round = 0; round < 3; ) {
        const int n = epoll_wait(ep, &e, 1, -1);
        if (n < 0) { assert(errno == EINTR); interrupted++; continue; }
        uint64_t v; assert(n == 1 && e.data.u32 == (unsigned) i && read(events[i], &v, 8) == 8 && v == 1 && mine == i && getpriority(PRIO_PROCESS, 0) == nice);
        round++; woken++;
    }
    close(ep); return NULL;
}
static void until(atomic_int *what, int n) { for (int i = 0; *what < n; i++) { assert(i < 5000); usleep(1000); } }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static int late;
// Waits with a limit: some end by themselves, each when it should, others before.
static void *wait_limited(void *p) {
    const int i = (int) (long) p, ms = 9000 + i * 10;
    int ep = epoll_create1(0); struct epoll_event e = {.events = EPOLLIN, .data.u32 = i};
    assert(!epoll_ctl(ep, EPOLL_CTL_ADD, i % 2 ? late : events[i], &e));
    const double start = now();
    const int n = epoll_wait(ep, &e, 1, ms); const double took = now() - start;
    if (i % 2) { assert(!n && took >= ms / 1e3 - .001 && took < ms / 1e3 + .5); }
    else assert(n == 1 && e.data.u32 == (unsigned) i && took > 6.5 && took < 8.5);
    // The next one has its own limit, from the same place in the code.
    const double again = now(); if (i % 2) { assert(!epoll_wait(ep, &e, 1, 100)); assert(now() - again < .6 && now() - again >= .099); }
    close(ep); return NULL;
}
static void limits(void) {
    pthread_t t[N]; uint64_t one = 1; late = eventfd(0, 0);
    for (int i = 0; i < N; i++) { events[i] = eventfd(0, 0); assert(!pthread_create(&t[i], NULL, wait_limited, (void *) (long) i)); }
    sleep(7);
    for (int i = 0; i < N; i += 2) assert(write(events[i], &one, 8) == 8);
    for (int i = 0; i < N; i++) { assert(!pthread_join(t[i], NULL)); close(events[i]); }
    puts("limits ok"); fflush(stdout);
}
// The same for futexes: none may be lost, given twice, or come late.
static atomic_int word, other, given, timed, broken, over;
static long futex(atomic_int *at, int op, int val, void *arg, atomic_int *to, int more) { return syscall(SYS_futex, at, op, val, arg, to, more); }
static void *sleep_once(void *p) {
    const int i = (int) (long) p;
    struct timespec limit = {.tv_sec = 9};
    const double start = now();
    const long r = futex(&word, FUTEX_WAIT_PRIVATE, 0, i % 4 == 3 ? &limit : NULL, NULL, 0);
    const int e = errno;
    if (!r) given++;
    else if (e == ETIMEDOUT) { timed++; assert(now() - start >= 8.999 && now() - start < 9.5); }
    else { assert(e == EINTR); broken++; }
    over++;
    return NULL;
}
static void started(pthread_t *t, void *(*f)(void *)) { for (int i = 0; i < N; i++) assert(!pthread_create(&t[i], NULL, f, (void *) (long) i)); }
static void joined(pthread_t *t) { for (int i = 0; i < N; i++) assert(!pthread_join(t[i], NULL)); }
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int jobs, done;
static void *worker(void *p) {
    (void) p;
    pthread_mutex_lock(&mutex);
    for (;;) {
        while (!jobs) pthread_cond_wait(&cond, &mutex);
        if (jobs < 0) break;
        jobs--; done++;
    }
    pthread_mutex_unlock(&mutex);
    return NULL;
}
static void futexes(void) {
    pthread_t t[N];
    // One wake wakes one, though the word stays the same; the rest time out or are requeued.
    started(t, sleep_once);
    sleep(6);
    for (int i = 0; i < 40; i++) assert(futex(&word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0) == 1);
    until(&over, 40); usleep(200000);
    assert(given == 40 && over == 40);
    assert(futex(&word, FUTEX_CMP_REQUEUE_PRIVATE, 20, (void *) 30L, &other, 0) == 50);
    until(&over, 60); usleep(200000);
    assert(given == 60 && over == 60);
    assert(futex(&other, FUTEX_WAKE_PRIVATE, 1000, NULL, NULL, 0) == 30);
    until(&over, 90);
    sleep(4);                              // those with a limit are over it
    const int left = N - over;
    assert(timed && given == 90);
    assert(futex(&word, FUTEX_WAKE_PRIVATE, 1000, NULL, NULL, 0) == left);
    joined(t);
    assert(given == 90 + left && !broken);
    // Just when they go to rest.
    given = timed = over = 0;
    started(t, sleep_once);
    usleep(900000);
    int sum = 0;
    while (sum + timed < N) { sum += futex(&word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0); usleep(20000); }
    joined(t);
    assert(given == sum && given + timed == N && !broken);
    // A signal ends the wait, or it is made again, as its handler says.
    given = timed = over = 0; const int before = handled;
    started(t, sleep_once);
    sleep(6);
    for (int i = 0; i < N; i++) assert(!pthread_kill(t[i], SIGUSR2));
    until(&handled, before + N); until(&broken, N);
    joined(t);
    assert(!given);
    // Workers that rest between bursts.
    started(t, worker);
    for (int i = 0; i < 4; i++) {
        pthread_mutex_lock(&mutex); jobs = 1000; pthread_mutex_unlock(&mutex);
        for (int k = 0; k < 1000; k++) pthread_cond_signal(&cond);
        const double start = now();
        for (;;) { pthread_mutex_lock(&mutex); const int n = done; pthread_mutex_unlock(&mutex); if (n == 1000 * (i + 1)) break; assert(now() - start < 5); usleep(1000); }
        sleep(i % 2 ? 1 : 6);
    }
    pthread_mutex_lock(&mutex); jobs = -1; pthread_mutex_unlock(&mutex);
    pthread_cond_broadcast(&cond);
    joined(t);
    puts("futexes ok"); fflush(stdout);
}
int main(void) {
    limits();
    sigaction(SIGUSR2, &(struct sigaction) {.sa_handler = handler}, NULL);
    futexes();
    pthread_t t[N]; uint64_t one = 1;
    sigaction(SIGUSR2, &(struct sigaction) {.sa_handler = handler}, NULL);
    for (int i = 0; i < N; i++) { assert((events[i] = eventfd(0, 0)) >= 0); assert(!pthread_create(&t[i], NULL, wait_long, (void *) (long) i)); }
    sleep(6);                              // all rest
    for (int i = 0; i < N; i++) assert(write(events[i], &one, 8) == 8);
    until(&woken, N);
    sleep(6);
    for (int i = 0; i < N; i++) assert(!pthread_kill(t[i], SIGUSR2));
    until(&handled, N); until(&interrupted, N);
    // Just when they go to rest.
    for (int i = 0; i < N; i++) { usleep(20000); assert(write(events[i], &one, 8) == 8); }
    until(&woken, 2 * N);
    sleep(6);
    pid_t pid = fork();                    // ends while its threads rest
    if (!pid) { for (int i = 0; i < 50; i++) { events[i] = eventfd(0, 0); pthread_create(&t[i], NULL, wait_long, (void *) (long) i); }
        for (int i = 0; i < N; i++) pthread_create(&t[i], NULL, sleep_once, (void *) (long) (i * 4));   // without a limit
        sleep(6); _exit(7); }
    int status; assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 7);
    for (int i = 0; i < N; i++) assert(write(events[i], &one, 8) == 8);
    for (int i = 0; i < N; i++) assert(!pthread_join(t[i], NULL));
    puts("rest ok"); return 0;
}
