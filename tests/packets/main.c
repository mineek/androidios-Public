// SOCK_SEQPACKET pairs behave as on Linux. It also runs on Linux itself.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
static int bad;
#define IS(e, want) do { errno = 0; long r_ = (e), w_ = (want); if (r_ != w_) { bad++; printf("line %d: %s is %ld (%s), not %ld\n", __LINE__, #e, r_, strerror(errno), w_); } } while (0)
#define FAILS(e, want) do { errno = 0; long r_ = (e); if (r_ != -1 || errno != want) { bad++; printf("line %d: %s is %ld (%s), not %s\n", __LINE__, #e, r_, strerror(errno), #want); } } while (0)
static char b[70000];
static int s[2];
static void pair(int flags) { IS(socketpair(AF_UNIX, SOCK_SEQPACKET | flags, 0, s), 0); }
static void done(void) { close(s[0]); close(s[1]); }
static int events(int fd, int want) { struct pollfd p = {fd, want, 0}; poll(&p, 1, 0); return p.revents; }
static void *later(void *what) {
    usleep(100000);
    if (*(char *) what == 'c') close(s[0]);
    if (*(char *) what == 's') shutdown(s[0], SHUT_WR);
    if (*(char *) what == 'r') while (recv(s[1], b, sizeof b, MSG_DONTWAIT) > 0) {}
    return NULL;
}
static pthread_t start(char *what) { pthread_t t; pthread_create(&t, NULL, later, what); return t; }
int main(void) {
    signal(SIGPIPE, SIG_IGN); setvbuf(stdout, NULL, _IONBF, 0);
    pair(0);
    int size = 32768; IS(setsockopt(s[0], SOL_SOCKET, SO_SNDBUF, &size, 4), 0); IS(setsockopt(s[1], SOL_SOCKET, SO_RCVBUF, &size, 4), 0);
    for (int i = 1; i <= 20; i++) IS(send(s[0], b, i * 24, MSG_DONTWAIT | MSG_NOSIGNAL), i * 24);
    for (int i = 1; i <= 10; i++) IS(recv(s[1], b, 5000, MSG_DONTWAIT), i * 24);
    for (int i = 11; i <= 15; i++) IS(read(s[1], b, 5000), i * 24);
    IS(recv(s[1], b, 10, MSG_PEEK), 10); IS(recv(s[1], b, 10, 0), 10);             // the rest of it is gone
    IS(recv(s[1], b, 5000, 0), 17 * 24);
    while (recv(s[1], b, 5000, MSG_DONTWAIT) > 0) {}
    IS(events(s[1], POLLIN), 0); FAILS(recv(s[1], b, 10, MSG_DONTWAIT), EAGAIN);
    IS(send(s[0], b, 30000, 0), 30000); IS(recv(s[1], b, sizeof b, 0), 30000);
    done(); pair(SOCK_NONBLOCK);                                                   // full
    int n = 0; while (send(s[0], b, 312, 0) == 312) n++;
    if (errno != EAGAIN || n < 30) { bad++; printf("full: %d, %s\n", n, strerror(errno)); }
    IS(events(s[0], POLLOUT), 0);
    int e = epoll_create1(0); struct epoll_event ev = {EPOLLOUT | EPOLLET}; epoll_ctl(e, EPOLL_CTL_ADD, s[0], &ev); while (epoll_wait(e, &ev, 1, 0) > 0) {}
    for (int i = 0; i < n; i++) IS(recv(s[1], b, 5000, 0), 312);
    IS(epoll_wait(e, &ev, 1, 1000), 1); IS(events(s[0], POLLOUT), POLLOUT); close(e);
    done(); pair(0);                                                               // full, and wait
    n = 0; while (send(s[0], b, 312, MSG_DONTWAIT) == 312) n++;
    pthread_t t = start("r"); IS(send(s[0], b, 312, 0), 312); pthread_join(t, NULL);
    done(); pair(0);                                                               // close
    send(s[0], b, 24, 0); send(s[0], b, 48, 0); close(s[0]);
    IS(events(s[1], POLLIN), POLLIN | POLLHUP);
    IS(recv(s[1], b, 5000, 0), 24); IS(read(s[1], b, 5000), 48);
    for (int i = 0; i < 3; i++) { IS(read(s[1], b, 5000), 0); IS(recv(s[1], b, 5000, 0), 0); IS(recv(s[1], b, 5000, MSG_DONTWAIT), 0); }
    FAILS(send(s[1], b, 5, MSG_NOSIGNAL), EPIPE); FAILS(write(s[1], b, 5), EPIPE); close(s[1]);
    for (int i = 0; i < 3; i++) {                                                  // while somebody waits
        pair(0); t = start("c"); struct pollfd p = {s[1], POLLIN, 0};
        if (i == 0) IS(read(s[1], b, 10), 0); else if (i == 1) IS(recv(s[1], b, 10, 0), 0); else IS(poll(&p, 1, 2000), 1);
        pthread_join(t, NULL); close(s[1]);
        pair(0); t = start("s");
        if (i == 0) IS(read(s[1], b, 10), 0); else if (i == 1) IS(recv(s[1], b, 10, 0), 0); else IS(poll(&p, 1, 2000), 1);
        pthread_join(t, NULL); IS(recv(s[1], b, 10, 0), 0);
        IS(send(s[1], b, 7, 0), 7); IS(recv(s[0], b, 10, 0), 7); FAILS(send(s[0], b, 7, MSG_NOSIGNAL), EPIPE); done();
    }
    pair(0);                                                                       // descriptors
    for (int i = 0; i < 4; i++) {
        int f[2]; pipe(f); char c[CMSG_SPACE(4)] = {0}; struct iovec v[2] = {{b, 10}, {b, 20 + i}}; struct msghdr m = {.msg_iov = v, .msg_iovlen = 2, .msg_control = c, .msg_controllen = sizeof c};
        struct cmsghdr *h = CMSG_FIRSTHDR(&m); h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(4); memcpy(CMSG_DATA(h), &f[0], 4);
        IS(sendmsg(s[0], &m, 0), 30 + i); IS(send(s[0], b, 5, 0), 5); write(f[1], &i, 4); close(f[0]); close(f[1]);
    }
    for (int i = 0; i < 4; i++) {
        char c[CMSG_SPACE(4)] = {0}; struct iovec v = {b, 1000}; struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = c, .msg_controllen = sizeof c};
        IS(recvmsg(s[1], &m, 0), 30 + i); struct cmsghdr *h = CMSG_FIRSTHDR(&m); int f = -1, x = -1;
        if (h) memcpy(&f, CMSG_DATA(h), 4); IS(read(f, &x, 4), 4); IS(x, i); close(f);
        m.msg_controllen = sizeof c; IS(recvmsg(s[1], &m, 0), 5); IS(m.msg_controllen, 0);
    }
    done();
    printf(bad ? "%d bad\n" : "ok\n", bad);
    return bad != 0;
}
