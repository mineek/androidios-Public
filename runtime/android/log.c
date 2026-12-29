#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "debug.h"
#include "kernel/calls.h"
#include "kernel/task.h"
#include "fs/poll.h"
#include "fs/sock.h"
#include "android/log.h"
extern const struct fd_ops socket_fdops;

// One datagram is one entry: the buffer's number, thread, time, and for text
// the priority, the tag and the message.
#pragma pack(push, 1)
struct header { uint8_t buffer; uint16_t tid; uint32_t sec, nsec; };
#pragma pack(pop)

static int least_priority(void) {
    static int least;
    if (!least) {                          // LX_LOG=V|D|I|W|E|F
        const char *v = getenv("LX_LOG"), *p = v && *v ? strchr("??VDIWEF", *v) : NULL;
        least = p ? (int) (p - "??VDIWEF") : 4;
        if (least < 2) for (least = 2; least < 7 && "??VDIWEF"[least] != *v; least++) ;
    }
    return least;
}

static ssize_t log_write(struct fd *UNUSED(fd), const void *buf, size_t size) {
    const struct header *h = buf;
    const char *p = (const char *) buf + sizeof *h, *end = (const char *) buf + size;
    if (size < sizeof *h + 3 || h->buffer == 2 || h->buffer == 5 || h->buffer == 6) return size;   // binary events
    const int priority = *p++;
    if (priority < least_priority()) return size;
    const char *tag = p, *text = memchr(p, 0, end - p);
    if (!text++) return size;
    if (end > text && !end[-1]) end--;
    static const char letters[] = "??VDIWEF";
    do {
        const char *line = memchr(text, '\n', end - text);
        const int n = (int) ((line ? line : end) - text);
        if (n) printk("%c %5d %5d %s: %.*s\n", priority < 8 ? letters[priority] : '?', current->tgid, h->tid, tag, n, text);
        text += n + 1;
    } while (text < end);
    return size;
}

static ssize_t log_read(struct fd *UNUSED(fd), void *UNUSED(buf), size_t UNUSED(size)) { return _EAGAIN; }
static int log_poll(struct fd *UNUSED(fd)) { return POLL_WRITE; }

void android_log_attach(struct fd *sock) {
    static struct fd_ops ops;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    if (!ops.close) {
        ops = socket_fdops;                // closed as the socket it still is
        ops.read = log_read; ops.write = log_write; ops.poll = log_poll;
    }
    pthread_mutex_unlock(&lock);
    sock->ops = &ops;
}
