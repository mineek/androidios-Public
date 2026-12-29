// /dev/ios-network. A read gives the whole description, one "name value" to a line; the next
// one waits until it is different. image/java/IosService.java makes an Android network of it.
#include <stdlib.h>
#include <string.h>
#include "kernel/calls.h"
#include "fs/poll.h"
#include "android/network.h"

static lock_t lock_ = LOCK_INITIALIZER;
static cond_t changed = COND_INITIALIZER;
static char now[NETWORK_TEXT] = "type none\n";
static _Atomic unsigned generation = 1;
static struct list readers = LIST_INITIALIZER(readers);
struct reader { struct list link; struct fd *fd; _Atomic unsigned seen; };

void network_changed(const char *text) {
    lock(&lock_);
    if (strcmp(now, text)) {
        strlcpy(now, text, sizeof now);
        generation++;
        notify(&changed);
        struct reader *r;                  // network_poll() takes no lock, so this may be done with ours
        list_for_each_entry(&readers, r, link) poll_wakeup(r->fd, POLL_READ);
    }
    unlock(&lock_);
}
#ifndef __APPLE__
void network_start(void) {}
#endif

static int network_open(int UNUSED(major), int UNUSED(minor), struct fd *fd) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    struct reader *r = calloc(1, sizeof *r);
    if (!r) return _ENOMEM;
    r->fd = fd; fd->data = r;
    lock(&lock_);
    list_add(&readers, &r->link);
    unlock(&lock_);
    pthread_once(&once, network_start);
    return 0;
}
static int network_close(struct fd *fd) {
    struct reader *r = fd->data;
    lock(&lock_);
    list_remove(&r->link);
    unlock(&lock_);
    free(r);
    return 0;
}
static ssize_t network_read(struct fd *fd, void *buf, size_t size) {
    struct reader *r = fd->data;
    int err = 0;
    lock(&lock_);
    while (r->seen == generation && !err) err = fd->flags & O_NONBLOCK_ ? _EAGAIN : wait_for(&changed, &lock_, NULL);
    const size_t n = strlen(now);
    if (!err && size < n) err = _EINVAL;
    if (!err) { memcpy(buf, now, n); r->seen = generation; }
    unlock(&lock_);
    return err ? err : (ssize_t) n;
}
static int network_poll(struct fd *fd) {
    struct reader *r = fd->data;
    return r->seen != generation ? POLL_READ : 0;
}

struct dev_ops network_dev = {
    .open = network_open,
    .fd = {.read = network_read, .poll = network_poll, .close = network_close},
};
