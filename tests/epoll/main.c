// Run with build/host/ish -r "$PWD/build/tests" /epoll
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static long long now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000LL + t.tv_nsec; }
static void add(int ep, int fd, unsigned events) { struct epoll_event e = {.events = events, .data.fd = fd}; assert(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e)); }
static int wait1(int ep, int ms, struct epoll_event *e) { return epoll_wait(ep, e, 1, ms); }

static void levels(int in, int out) {
    struct epoll_event e; char c[8];
    int ep = epoll_create1(0);
    add(ep, in, EPOLLIN);
    assert(wait1(ep, 0, &e) == 0 && wait1(ep, 5, &e) == 0);
    assert(write(out, "abc", 3) == 3);
    for (int i = 0; i < 3; i++) { assert(wait1(ep, 1000, &e) == 1 && e.data.fd == in && e.events == EPOLLIN); assert(read(in, c, 1) == 1); }
    assert(wait1(ep, 0, &e) == 0 && wait1(ep, 5, &e) == 0);
    // Read empty and filled again without a wait between.
    assert(write(out, "a", 1) == 1 && read(in, c, 8) == 1 && write(out, "b", 1) == 1);
    assert(wait1(ep, 1000, &e) == 1 && read(in, c, 8) == 1 && c[0] == 'b');
    assert(wait1(ep, 0, &e) == 0);
    close(ep);
    // Edges: one for each write. (Darwin may add one when a part is read.)
    ep = epoll_create1(0);
    add(ep, in, EPOLLIN | EPOLLET);
    assert(write(out, "abc", 3) == 3);
    assert(wait1(ep, 1000, &e) == 1 && wait1(ep, 0, &e) == 0 && wait1(ep, 5, &e) == 0);
    assert(read(in, c, 1) == 1); wait1(ep, 5, &e);
    assert(write(out, "d", 1) == 1 && wait1(ep, 1000, &e) == 1 && wait1(ep, 0, &e) == 0);
    assert(read(in, c, 8) == 3);
    // Once, until armed again.
    e = (struct epoll_event) {.events = EPOLLIN | EPOLLONESHOT, .data.fd = in};
    assert(!epoll_ctl(ep, EPOLL_CTL_MOD, in, &e));
    assert(write(out, "x", 1) == 1 && wait1(ep, 1000, &e) == 1 && wait1(ep, 5, &e) == 0);
    e = (struct epoll_event) {.events = EPOLLIN | EPOLLONESHOT, .data.fd = in};
    assert(!epoll_ctl(ep, EPOLL_CTL_MOD, in, &e) && wait1(ep, 1000, &e) == 1 && read(in, c, 8) == 1);
    close(ep);
}
static void nested(void) {
    struct epoll_event e; uint64_t v = 1;
    int inner = epoll_create1(0), outer = epoll_create1(0), ev = eventfd(0, 0);
    add(outer, inner, EPOLLIN);
    assert(wait1(outer, 5, &e) == 0);
    add(inner, ev, EPOLLIN);
    assert(wait1(outer, 5, &e) == 0);
    assert(write(ev, &v, 8) == 8 && wait1(outer, 1000, &e) == 1 && e.data.fd == inner);
    assert(read(ev, &v, 8) == 8 && wait1(outer, 5, &e) == 0);
    close(inner); close(outer); close(ev);
}
// A looper as Android's: messages by socket and eventfd, among idle others.
enum { ROUNDS = 30000 };
struct side { int ep, in, out; };
static void *looper(void *arg) {
    struct side *s = arg; struct epoll_event e; char c[16];
    for (int i = 0; i < ROUNDS; i++) {
        const long long at = now();
        assert(epoll_wait(s->ep, &e, 1, -1) == 1 && e.data.fd == s->in);
        assert(now() - at < 500000000);    // a lost wake is found after a second or more
        assert(read(s->in, c, 8) == 8 && write(s->out, c, 8) == 8);
    }
    return NULL;
}
static void rounds(const char *what, int a_in, int a_out, int b_in, int b_out) {
    struct side s = {epoll_create1(0), b_in, a_out}; struct epoll_event e; uint64_t v = 1;
    int idle[24][2], ep = epoll_create1(0);
    for (int i = 0; i < 24; i++) { assert(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, idle[i])); add(s.ep, idle[i][0], EPOLLIN); }
    add(s.ep, b_in, EPOLLIN); add(ep, a_in, EPOLLIN);
    pthread_t t; assert(!pthread_create(&t, NULL, looper, &s));
    const long long start = now();
    for (int i = 0; i < ROUNDS; i++) { assert(write(b_out, &v, 8) == 8 && epoll_wait(ep, &e, 1, -1) == 1 && read(a_in, &v, 8) == 8); }
    printf("%s: %lld ns/round trip\n", what, (now() - start) / ROUNDS);
    assert(!pthread_join(t, NULL));
    for (int i = 0; i < 24; i++) { close(idle[i][0]); close(idle[i][1]); }
    close(s.ep); close(ep);
}
static void on_signal(int sig) { (void) sig; }
static _Atomic int got, stop;
static void *interrupted(void *arg) {
    struct epoll_event e;
    while (!stop) { assert(epoll_wait(*(int *) arg, &e, 1, -1) == -1 && errno == EINTR); got++; }
    return NULL;
}
static void signals(void) {
    struct sigaction sa = {.sa_handler = on_signal}; sigaction(SIGUSR1, &sa, NULL);
    int ep = epoll_create1(0); pthread_t t;
    assert(!pthread_create(&t, NULL, interrupted, &ep));
    for (int i = 0; i < 3000; i++) {
        const int had = got; const long long at = now();
        if (i == 2999) stop = 1;
        assert(!pthread_kill(t, SIGUSR1));
        // Signals can merge, or come before the wait: send again, as rarely as that is.
        while (got == had) if (now() - at > 100000000) { pthread_kill(t, SIGUSR1); usleep(1000); }
    }
    assert(!pthread_join(t, NULL)); close(ep);
}
int main(void) {
    int p[2], s[2], q[2]; struct epoll_event e; uint64_t v;
    assert(!pipe(p) && !socketpair(AF_UNIX, SOCK_STREAM, 0, s) && !socketpair(AF_UNIX, SOCK_SEQPACKET, 0, q));
    levels(p[0], p[1]); levels(s[0], s[1]);
    nested();
    int ep = epoll_create1(0), timer = timerfd_create(CLOCK_MONOTONIC, 0);
    add(ep, timer, EPOLLIN); add(ep, s[0], EPOLLIN | EPOLLRDHUP); add(ep, p[0], EPOLLIN);
    struct itimerspec in = {.it_value.tv_nsec = 3000000}; assert(!timerfd_settime(timer, 0, &in, NULL));
    assert(wait1(ep, 1000, &e) == 1 && e.data.fd == timer && read(timer, &v, 8) == 8 && wait1(ep, 0, &e) == 0);
    close(p[1]); assert(wait1(ep, 1000, &e) == 1 && e.data.fd == p[0] && e.events & EPOLLHUP); close(p[0]);
    assert(wait1(ep, 0, &e) == 0);
    close(s[1]); assert(wait1(ep, 1000, &e) == 1 && e.data.fd == s[0] && e.events & EPOLLIN); close(s[0]);
    signals();
    int a = eventfd(0, 0), b = eventfd(0, 0), x[2], y[2];
    rounds("eventfd", a, a, b, b);
    assert(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, x) && !socketpair(AF_UNIX, SOCK_SEQPACKET, 0, y));
    rounds("socket", x[0], x[1], y[0], y[1]);
    puts("epoll ok");
}
