// Threads that map, split, replace and unmap memory of all kinds: each finds what it
// wrote, and new memory is empty. LX_ROOM=<GB> build/host/ish -r "$PWD/build/tests" /mapstress
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#define PAGE 16384ul
#define N 64
static int file;
static struct piece { uint64_t *at; size_t pages; uint64_t tag; int kind; } all[8][N];
static void check(struct piece *p) {
    for (size_t i = 0; i < p->pages; i++) {
        uint64_t *w = p->at + i * PAGE / 8;
        if (p->kind == 2) assert(w[0] == i && w[1] == ~i); else assert(w[0] == p->tag + i && w[PAGE / 8 - 1] == p->tag - i);
    }
}
static void *work(void *arg) {
    const long me = (long) arg; unsigned seed = me * 7919 + 1; uint64_t tag = me << 40;
    struct piece *mine = all[me];
    for (int round = 0; round < 6000; round++) {
        struct piece *p = &mine[rand_r(&seed) % N];
        if (p->at) {
            check(p);
            const size_t cut = rand_r(&seed) % (p->pages + 1);
            if (cut && cut < p->pages) {
                // A hole in it, which is mapped again.
                assert(!munmap(p->at, cut * PAGE));
                if (mmap(p->at, cut * PAGE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == p->at) { assert(!*p->at); assert(!munmap(p->at, cut * PAGE)); }
                assert(!munmap((char *) p->at + cut * PAGE, (p->pages - cut) * PAGE));
            } else assert(!munmap(p->at, p->pages * PAGE));
            p->at = NULL;
            continue;
        }
        p->pages = 1 + rand_r(&seed) % (round % 50 ? 24 : 1500); p->kind = rand_r(&seed) % 4; p->tag = tag += 1 << 20;
        const size_t len = p->pages * PAGE;
        if (p->kind == 2) { if (p->pages > 64) p->pages = 64; p->at = mmap(NULL, p->pages * PAGE, PROT_READ, MAP_PRIVATE, file, 0); assert(p->at != MAP_FAILED); check(p); continue; }
        if (p->kind == 0) p->at = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        else if (p->kind == 3) p->at = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        else {                             // like a stack: aligned within more, then made accessible
            char *q = mmap(NULL, len + 4 * PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); assert(q != MAP_FAILED);
            assert(!munmap(q, 2 * PAGE) && !munmap(q + 2 * PAGE + len, 2 * PAGE));
            p->at = (void *) (q + 2 * PAGE); assert(!mprotect(p->at, len, PROT_READ | PROT_WRITE));
        }
        assert(p->at != MAP_FAILED);
        for (size_t i = 0; i < p->pages; i++) { uint64_t *w = p->at + i * PAGE / 8; assert(!w[0] && !w[PAGE / 8 - 1]); w[0] = p->tag + i; w[PAGE / 8 - 1] = p->tag - i; }
    }
    for (int i = 0; i < N; i++) if (mine[i].at) { check(&mine[i]); if (i % 2) { assert(!munmap(mine[i].at, mine[i].pages * PAGE)); mine[i].at = NULL; } }
    return NULL;
}
int main(void) {
    file = open("/mapstress.data", O_RDWR | O_CREAT | O_TRUNC, 0600); assert(file >= 0);
    for (uint64_t i = 0; i < 64; i++) { uint64_t w[2] = {i, ~i}; assert(pwrite(file, w, 16, i * PAGE) == 16); }
    assert(!ftruncate(file, 64 * PAGE));
    for (int p = 0; p < 4; p++) if (!fork()) {
        pthread_t t[8];
        for (long i = 0; i < 8; i++) assert(!pthread_create(&t[i], NULL, work, (void *) i));
        for (int i = 0; i < 8; i++) pthread_join(t[i], NULL);
        const pid_t c = fork();            // has all that is left
        if (!c) { for (int k = 0; k < 8; k++) for (int i = 0; i < N; i++) if (all[k][i].at) check(&all[k][i]); _exit(7); }
        int s; assert(waitpid(c, &s, 0) == c && WIFEXITED(s) && WEXITSTATUS(s) == 7); _exit(7);
    }
    for (int p = 0; p < 4; p++) { int s; assert(wait(&s) > 0 && WIFEXITED(s) && WEXITSTATUS(s) == 7); }
    unlink("/mapstress.data"); puts("mapstress ok");
}
