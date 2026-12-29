// /dev/ios-packages. A read waits for a file and gives its name; pread() gives its contents and
// lseek(SEEK_END) its size. Then a write says how it went ("ok NAME" or "failed WHY"),
// and it starts over. image/java/IosService.java is the only one that has it open.
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "kernel/calls.h"
#include "fs/dev.h"
#include "fs/poll.h"
#include "android/packages.h"

struct job {
    struct job *next;
    int fd;
    bool named;
    void (*done)(void *arg, bool ok, const char *text);
    void *arg;
    char name[256];
};
static lock_t lock_ = LOCK_INITIALIZER;
static cond_t more = COND_INITIALIZER;
static struct job *first;                  // the one that is being read

void packages_install(int fd, const char *name, void (*done)(void *, bool, const char *), void *arg) {
    struct job *j = calloc(1, sizeof *j);
    if (!j) abort();
    j->fd = fd; j->done = done; j->arg = arg;
    strlcpy(j->name, name, sizeof j->name);
    lock(&lock_);
    struct job **at = &first;
    while (*at) at = &(*at)->next;
    *at = j;
    notify(&more);
    unlock(&lock_);
}

static void finish(bool ok, const char *text) {
    lock(&lock_);
    struct job *j = first;
    if (j) first = j->next;
    unlock(&lock_);
    if (!j) return;
    close(j->fd);
    j->done(j->arg, ok, text);
    free(j);
}

static int packages_open(int UNUSED(major), int UNUSED(minor), struct fd *UNUSED(fd)) { return 0; }
static int packages_close(struct fd *UNUSED(fd)) {         // it ended; what is not begun waits for the next one
    lock(&lock_);
    const bool begun = first && first->named;
    unlock(&lock_);
    if (begun) finish(false, "Android's package installer stopped.");
    return 0;
}
static ssize_t packages_read(struct fd *UNUSED(fd), void *buf, size_t size) {
    int err = 0;
    lock(&lock_);
    while (!first && !err) err = wait_for(&more, &lock_, NULL);
    struct job *j = first;
    unlock(&lock_);
    if (err) return err;
    const size_t n = strlen(j->name);
    if (size < n) return _EINVAL;
    memcpy(buf, j->name, n);
    // The thread that installs also puts the data of games in place, in a directory of this group.
    const uid_t_ ext_obb_rw = 1079;
    bool member = false;
    for (unsigned i = 0; i < current->ngroups; i++) member |= current->groups[i] == ext_obb_rw;
    if (!member && current->ngroups < MAX_GROUPS) current->groups[current->ngroups++] = ext_obb_rw;
    j->named = true;
    return n;
}
// The file that was named last. Only the one that reads it ends it, with a write.
static int contents(void) {
    lock(&lock_);
    const int fd = first && first->named ? first->fd : -1;
    unlock(&lock_);
    return fd;
}
static ssize_t packages_pread(struct fd *UNUSED(fd), void *buf, size_t size, off_t at) {
    const int from = contents();
    if (from < 0) return _EINVAL;
    ssize_t n;
    do n = pread(from, buf, size, at); while (n < 0 && errno == EINTR);
    return n < 0 ? errno_map() : n;
}
static off_t_ packages_lseek(struct fd *UNUSED(fd), off_t_ off, int whence) {
    struct stat st;
    const int of = contents();
    return of < 0 || off || whence != LSEEK_END ? _EINVAL : fstat(of, &st) ? errno_map() : st.st_size;
}
static ssize_t packages_write(struct fd *UNUSED(fd), const void *buf, size_t size) {
    char text[1024];
    const size_t n = size < sizeof text - 1 ? size : sizeof text - 1;
    memcpy(text, buf, n); text[n] = 0;
    const char *space = strchr(text, ' ');
    finish(!strncmp(text, "ok", 2), space ? space + 1 : "");
    return size;
}

struct dev_ops packages_dev = {
    .open = packages_open,
    .fd = {.read = packages_read, .pread = packages_pread, .lseek = packages_lseek, .write = packages_write, .close = packages_close},
};
