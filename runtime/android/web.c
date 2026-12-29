#include <stdlib.h>
#include <string.h>
#include "kernel/calls.h"
#include "fs/poll.h"
#include "android/web.h"

struct message { struct message *next; size_t size, done; uint8_t bytes[]; };
struct session {
    struct list link; struct fd *fd;
    uint32_t number, secret, uid;
    struct message *first, **last;         // to Android
    uint8_t *in; size_t filled, room;      // from there, until a message is complete
};
static struct list sessions = LIST_INITIALIZER(sessions);
static lock_t lock_ = LOCK_INITIALIZER;
static cond_t more = COND_INITIALIZER;
static const struct web_host *the_host;
void (*web_shown)(const struct web_place *, unsigned);
#define LARGEST (256u << 20)

void web_host(const struct web_host *host) { the_host = host; }

static void queue(struct session *s, const void *text, size_t size) {
    struct message *m = malloc(sizeof *m + 4 + size);
    if (!m) return;
    *m = (struct message) {.size = 4 + size};
    const uint32_t n = (uint32_t) size;
    memcpy(m->bytes, &n, 4); memcpy(m->bytes + 4, text, size);
    *s->last = m; s->last = &m->next;
    notify(&more);
    poll_wakeup(s->fd, POLL_READ);         // web_poll() takes no lock
}
void web_send(uint32_t number, const void *text, size_t size) {
    struct session *s;
    if (size > LARGEST) return;
    lock(&lock_);
    list_for_each_entry(&sessions, s, link) if (s->number == number) { queue(s, text, size); break; }
    unlock(&lock_);
}

static int web_open(int UNUSED(major), int UNUSED(minor), struct fd *fd) {
    static uint32_t numbers;
    if (!the_host) return _ENODEV;
    struct session *s = calloc(1, sizeof *s);
    if (!s) return _ENOMEM;
    s->last = &s->first; s->fd = fd; s->uid = current->euid; s->secret = arc4random();
    fd->data = s;
    char hello[80];
    lock(&lock_);
    s->number = ++numbers;
    list_add(&sessions, &s->link);
    queue(s, hello, snprintf(hello, sizeof hello, "{\"session\":%u,\"secret\":%u}", s->number, s->secret));
    unlock(&lock_);
    return 0;
}
static int web_close(struct fd *fd) {
    struct session *s = fd->data;
    lock(&lock_);
    list_remove(&s->link);
    unlock(&lock_);
    the_host->gone(s->number);
    for (struct message *m = s->first, *next; m; m = next) { next = m->next; free(m); }
    free(s->in);
    free(s);
    return 0;
}
static ssize_t web_read(struct fd *fd, void *buf, size_t size) {
    struct session *s = fd->data;
    int err = 0;
    size_t n = 0;
    lock(&lock_);
    while (!s->first && !err) err = fd->flags & O_NONBLOCK_ ? _EAGAIN : wait_for(&more, &lock_, NULL);
    struct message *m = s->first;
    if (m) {
        err = 0;
        n = m->size - m->done < size ? m->size - m->done : size;
        memcpy(buf, m->bytes + m->done, n);
        m->done += n;
        if (m->done == m->size) {
            if (!(s->first = m->next)) s->last = &s->first;
            free(m);
        }
    }
    unlock(&lock_);
    return err ? err : (ssize_t) n;
}
static ssize_t web_write(struct fd *fd, const void *buf, size_t size) {
    struct session *s = fd->data;
    lock(&lock_);
    if (s->filled + size > s->room) {
        const size_t room = (s->filled + size) * 2;
        uint8_t *in = room > 2ull * LARGEST ? NULL : realloc(s->in, room);
        if (!in) { unlock(&lock_); return _ENOMEM; }
        s->in = in; s->room = room;
    }
    memcpy(s->in + s->filled, buf, size); s->filled += size;
    size_t at = 0;
    for (uint32_t n; s->filled - at >= 4; at += 4 + (size_t) n) {
        memcpy(&n, s->in + at, 4);
        if (n > LARGEST) { s->filled = 0; unlock(&lock_); return _EINVAL; }
        if (s->filled - at - 4 < n) break;
        the_host->message(s->number, s->uid, s->in + at + 4, n);     // takes a copy
    }
    memmove(s->in, s->in + at, s->filled - at); s->filled -= at;
    if (!s->filled) { free(s->in); s->in = NULL; s->room = 0; }
    unlock(&lock_);
    return size;
}
static int web_poll(struct fd *fd) {
    struct session *s = fd->data;
    return POLL_WRITE | (s->first ? POLL_READ : 0);
}

struct dev_ops web_dev = {
    .open = web_open,
    .fd = {.read = web_read, .write = web_write, .poll = web_poll, .close = web_close},
};

// 64 bits of magic, then session, view and secret. Three to a pixel: red, green, blue.
bool web_marked(const uint32_t *pixels, size_t stride, struct web_place *place) {
    if ((*pixels & 0xfefefe) != 0xfefefe) return false;
    uint32_t words[5] = {0};
    for (unsigned bit = 0; bit < 160; bit++) {
        const unsigned p = bit / 3;
        const uint32_t color = *(const uint32_t *) ((const char *) pixels + p / WEB_MARK * stride + p % WEB_MARK * 4);
        if ((color >> bit % 3 * 8 & 0xfe) != 0xfe) return false;
        words[bit / 32] |= (color >> bit % 3 * 8 & 1) << bit % 32;
    }
    if (((uint64_t) words[1] << 32 | words[0]) != WEB_MAGIC) return false;
    bool real = false;
    struct session *s;
    lock(&lock_);
    list_for_each_entry(&sessions, s, link) if (s->number == words[2]) real = s->secret == words[4];
    unlock(&lock_);
    place->session = words[2]; place->view = words[3];
    return real;
}
