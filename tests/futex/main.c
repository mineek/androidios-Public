// Run with build/host/ish -r "$PWD/build/tests" /futex
#include <assert.h>
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int word, dest;
static long op(int *addr, int cmd, int val, long n, int *other, int mask) {
    return syscall(SYS_futex, addr, cmd | FUTEX_PRIVATE_FLAG, val, n, other, mask);
}
static void *waiter(void *arg) {
    assert(op(&word, FUTEX_WAIT_BITSET, 0, 0, NULL, 2) == 0);
    return NULL;
}
static long long now(void) {
    struct timespec t;
    assert(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}
static void *shared_waiter(void *addr) {
    struct timespec timeout = {.tv_sec = 3};
    assert(syscall(SYS_futex, addr, FUTEX_WAIT, 0, &timeout, NULL, 0) == 0);
    return NULL;
}
static void shared_alias(void) {
    int fd = syscall(SYS_memfd_create, "futex", 0);
    const size_t page = getpagesize();
    assert(fd >= 0 && !ftruncate(fd, page));
    int *a = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int *b = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    assert(a != MAP_FAILED && b != MAP_FAILED && a != b);
    pthread_t t;
    assert(!pthread_create(&t, NULL, shared_waiter, a));
    long long deadline = now() + 2000000000;
    do {
        assert(now() < deadline);
        usleep(1000);
        assert(op(a, FUTEX_WAKE, 1, 0, NULL, 0) == 0);
    } while (syscall(SYS_futex, b, FUTEX_WAKE, 1, 0, NULL, 0) != 1);
    assert(!pthread_join(t, NULL));
    munmap(a, page);
    munmap(b, page);
    close(fd);
}
int main(void) {
    shared_alias();
    assert(op(NULL, FUTEX_WAKE, 1, 0, NULL, 0) == -1 && errno == EFAULT);
    assert(op(&word, FUTEX_WAKE_BITSET, 1, 0, NULL, 0) == -1 && errno == EINVAL);
    assert(op(&word, FUTEX_CMP_REQUEUE, 0, 1, &dest, 1) == -1 && errno == EAGAIN);
    struct timespec delay = {.tv_nsec = 1000000};
    assert(op(&word, FUTEX_WAIT, 0, (long)&delay, NULL, 0) == -1 && errno == ETIMEDOUT);
    pthread_t t;
    assert(!pthread_create(&t, NULL, waiter, NULL));
    // Move one sleeping waiter, then check its mask survived the move.
    long long deadline = now() + 2000000000;
    while (op(&word, FUTEX_REQUEUE, 0, 1, &dest, 0) != 1) {
        assert(now() < deadline);
        usleep(1000);
    }
    assert(op(&dest, FUTEX_WAKE_BITSET, 1, 0, NULL, 1) == 0);
    assert(op(&dest, FUTEX_WAKE_BITSET, 1, 0, NULL, 2) == 1);
    assert(!pthread_join(t, NULL));

    const int count = 200000;
    long long start = now();
    for (int i = 0; i < count; i++) assert(op(&word, FUTEX_WAKE, 1, 0, NULL, 0) == 0);
    long long middle = now();
    for (int i = 0; i < count; i++) assert(op(&word, FUTEX_WAIT, 1, 0, NULL, 0) == -1 && errno == EAGAIN);
    printf("ns/call: empty wake %lld, mismatched wait %lld\n", (middle - start) / count, (now() - middle) / count);
}
