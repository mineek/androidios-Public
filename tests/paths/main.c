// Path walks and metadata: what a path names must be right after every change,
// also while others change it.   paths [directory]
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { printf("FAILED line %d: %s (errno %d)\n", __LINE__, #x, errno); exit(1); } } while (0)

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e9 + t.tv_nsec; }
static void put(const char *path, const char *text) {
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    CHECK(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t) strlen(text)); close(fd);
}
static int has(const char *path, const char *text) {
    char b[64]; int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, b, sizeof b); close(fd);
    return n == (ssize_t) strlen(text) && !memcmp(b, text, n);
}
static int gone(const char *path) { struct stat s; return stat(path, &s) < 0 && errno == ENOENT && access(path, F_OK) < 0 && errno == ENOENT; }

static void changes(void) {
    struct stat s, t; char b[64];
    CHECK(gone("a/b/c"));                                   // remembered as missing
    CHECK(!mkdir("a", 0755) && !mkdir("a/b", 0755) && gone("a/b/c"));
    put("a/b/c", "one"); CHECK(has("a/b/c", "one"));
    CHECK(!stat("a/b/c", &s) && S_ISREG(s.st_mode) && s.st_size == 3);
    CHECK(gone("z/b/c") && !rename("a", "z"));              // a tree moves
    CHECK(gone("a/b/c") && gone("a/b") && has("z/b/c", "one"));
    CHECK(!stat("z/b/c", &t) && t.st_ino == s.st_ino && !rename("z", "a") && has("a/b/c", "one"));
    put("a/b/new", "two"); CHECK(!stat("a/b/new", &s) && !rename("a/b/new", "a/b/c") && gone("a/b/new"));
    CHECK(has("a/b/c", "two") && !stat("a/b/c", &t) && t.st_ino == s.st_ino);
    CHECK(!rename("a/b/c", "a/b/c") && has("a/b/c", "two"));
    CHECK(!chmod("a/b/c", 0600) && !stat("a/b/c", &s) && (s.st_mode & 07777) == 0600);
    CHECK(!link("a/b/c", "a/d") && !stat("a/d", &t) && t.st_ino == s.st_ino && !chmod("a/d", 0640));
    CHECK(!stat("a/b/c", &s) && (s.st_mode & 07777) == 0640 && !unlink("a/b/c") && gone("a/b/c") && has("a/d", "two"));
    CHECK(mkdir("a/b", 0700) < 0 && errno == EEXIST && !stat("a/b", &s) && (s.st_mode & 07777) == 0755);
    CHECK(rename("a/none", "a/b/x") < 0 && errno == ENOENT && gone("a/b/x"));
    CHECK(rmdir("a") < 0 && has("a/d", "two") && rename("a/d", "a/b") < 0 && has("a/d", "two"));
    CHECK(!symlink("b", "a/l") && readlink("a/l", b, sizeof b) == 1 && readlink("a/l", b, sizeof b) == 1);
    put("a/l/in", "three"); CHECK(has("a/b/in", "three") && !lstat("a/l", &s) && S_ISLNK(s.st_mode));
    CHECK(!mkdir("a/e", 0755)); put("a/e/in", "four");
    CHECK(!symlink("e", "a/m") && !rename("a/m", "a/l") && has("a/l/in", "four"));      // a link replaces a link
    CHECK(!unlink("a/l") && gone("a/l/in") && !mkdir("a/l", 0755) && gone("a/l/in"));   // a directory instead of it
    CHECK(!unlink("a/e/in") && !rmdir("a/e") && gone("a/e") && !symlink("b", "a/e") && has("a/e/in", "three"));
    CHECK(open("a/d/x", O_RDONLY) < 0 && errno == ENOTDIR && stat("a/d/", &s) < 0 && errno == ENOTDIR);
    CHECK(!unlink("a/e") && !symlink("e", "a/e") && stat("a/e", &s) < 0 && errno == ELOOP);
    // Numbers of deleted files are used again: neither stat nor target may stay behind.
    for (int i = 0; i < 300; i++) {
        char want[8]; int n = sprintf(want, "%d", i);
        CHECK(!symlink(want, "n") && readlink("n", b, sizeof b) == n && !memcmp(b, want, n) && !unlink("n"));
        int fd = open("n", O_CREAT | O_EXCL | O_RDWR, 0600 + i % 8);
        CHECK(fd >= 0 && !fstat(fd, &s) && !stat("n", &t) && S_ISREG(t.st_mode) && s.st_mode == t.st_mode && s.st_ino == t.st_ino);
        close(fd); CHECK(!unlink("n"));
    }
}

static _Atomic int stop;
static void *replacer(void *arg) {
    char tmp[16]; sprintf(tmp, "t%ld", (long) arg);
    for (int i = 0; !stop; i++) {
        int big = i & 1, fd = open(tmp, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        CHECK(fd >= 0 && !ftruncate(fd, big ? 1000 : 10) && !fchmod(fd, big ? 0600 : 0644)); close(fd);
        CHECK(!rename(tmp, "shared"));
    }
    return NULL;
}
static void *looker(void *arg) {
    long n = 0; struct stat s; (void) arg;
    for (; !stop; n++) {
        CHECK(!stat("shared", &s));                         // there is always one, and its halves belong together
        CHECK((s.st_mode & 0777) == (s.st_size == 1000 ? 0600 : 0644) && (s.st_size == 1000 || s.st_size == 10));
    }
    return (void *) n;
}
static void race(void) {
    pthread_t t[6]; void *n; long looks = 0;
    put("shared", "0123456789");
    for (long i = 0; i < 6; i++) pthread_create(&t[i], NULL, i < 2 ? replacer : looker, (void *) i);
    sleep(2); stop = 1;
    for (int i = 0; i < 6; i++) { pthread_join(t[i], &n); if (i >= 2) looks += (long) n; }
    printf("replaced while looking: %ld looks\n", looks);
}

static char deep[256];
static void *stats(void *arg) { struct stat s; (void) arg; for (int i = 0; i < 20000; i++) CHECK(!stat(deep, &s)); return NULL; }
static void speed(void) {
    struct stat s; double t;
    strcpy(deep, "p"); mkdir(deep, 0755);
    for (int i = 0; i < 7; i++) { strcat(deep, "/some.package"); mkdir(deep, 0755); }
    strcat(deep, "/base.apk"); put(deep, "x");
#define TIME(what, n, ...) t = now(); for (int i = 0; i < n; i++) { __VA_ARGS__; } printf("%-28s %7.2f us\n", what, (now() - t) / n / 1000)
    TIME("stat, 9 deep", 20000, stat(deep, &s));
    TIME("access, missing, 9 deep", 20000, deep[strlen(deep) - 1] = 'x'; access(deep, F_OK)); deep[strlen(deep) - 1] = 'k';
    TIME("open + close, 9 deep", 20000, close(open(deep, O_RDONLY)));
    TIME("replace a file", 2000, put("tmp", "x"); rename("tmp", "file"));
    TIME("replace a file, stat", 2000, put("tmp", "x"); rename("tmp", "file"); for (int k = 0; k < 10; k++) stat(deep, &s));
    pthread_t th[4]; t = now();
    for (int i = 0; i < 4; i++) pthread_create(&th[i], NULL, stats, NULL);
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    printf("%-28s %7.2f us\n", "stat, 4 threads (each)", (now() - t) / 20000 / 1000);
}

int main(int argc, char **argv) {
    char dir[] = "/tmp/pathsXXXXXX";
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc > 1) CHECK(!chdir(argv[1]));
    else { mkdir("/tmp", 0777); CHECK(mkdtemp(dir) && !chdir(dir)); }
    changes(); if (!getenv("NO_RACE")) race(); speed();
    puts("ok");
}
