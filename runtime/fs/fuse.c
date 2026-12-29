// FUSE: filesystems served by a guest process through /dev/fuse. Android's shared
// storage is one, served by MediaProvider.
//
// Paths are walked by asking for each name; the server says how long its answers are
// valid. Files may be opened "passthrough": then their data is read, written and mapped
// directly in a file that the server named, without asking it again.
//
// Requests wait for their answers on the stack of who makes them. Nothing here may be
// called with a lock that the server needs to answer.
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/fuse.h"
#include "fs/path.h"
#include "fs/poll.h"
#include "fs/real.h"

enum { LOOKUP = 1, FORGET, GETATTR, SETATTR, READLINK, SYMLINK, MKNOD = 8, MKDIR, UNLINK, RMDIR, RENAME, LINK, OPEN, READ, WRITE,
    STATFS, RELEASE, FSYNC = 20, INIT = 26, OPENDIR, READDIR, RELEASEDIR, FSYNCDIR, ACCESS = 34, CREATE, READDIRPLUS = 44 };
enum { INVAL_INODE = 2, INVAL_ENTRY = 3, DELETE = 6 };

struct in_header { uint32_t len, op; uint64_t unique, node; uint32_t uid, gid, pid, extra; };
struct out_header { uint32_t len; int32_t error; uint64_t unique; };
struct fattr { uint64_t ino, size, blocks, atime, mtime, ctime; uint32_t atime_nsec, mtime_nsec, ctime_nsec, mode, nlink, uid, gid, rdev, blksize, flags; };
struct entry_out { uint64_t node, generation, entry_valid, attr_valid; uint32_t entry_valid_nsec, attr_valid_nsec; struct fattr attr; };
struct attr_out { uint64_t valid; uint32_t valid_nsec, pad; struct fattr attr; };
struct open_out { uint64_t fh; uint32_t flags; int32_t backing; };
struct init_in { uint32_t major, minor, max_readahead, flags, flags2, unused[11]; };
struct init_out { uint32_t major, minor, max_readahead, flags; uint16_t max_background, congestion; uint32_t max_write, time_gran;
    uint16_t max_pages, map_alignment; uint32_t flags2, max_stack_depth, unused[6]; };
struct setattr_in { uint32_t valid, pad; uint64_t fh, size, lock_owner, atime, mtime, ctime; uint32_t atime_nsec, mtime_nsec, ctime_nsec, mode, unused4, uid, gid, unused5; };
struct rw_in { uint64_t fh, offset; uint32_t size, rw_flags; uint64_t lock_owner; uint32_t flags, pad; };
struct dirent_ { uint64_t ino, off; uint32_t namelen, type; char name[]; };
_Static_assert(sizeof(struct in_header) == 40 && sizeof(struct entry_out) == 128 && sizeof(struct attr_out) == 104 && sizeof(struct setattr_in) == 88 &&
    sizeof(struct init_in) == 64 && sizeof(struct init_out) == 64 && sizeof(struct rw_in) == 40, "FUSE's layout");

#define F_ASYNC_READ (1u << 0)
#define F_BIG_WRITES (1u << 5)
#define F_READDIRPLUS (1u << 13)
#define F_PARALLEL_DIROPS (1u << 18)
#define F_MAX_PAGES (1u << 22)
#define F_INIT_EXT (1u << 30)
#define F_PASSTHROUGH_ANDROID (1u << 31)   // before Linux had it
#define F2_PASSTHROUGH (1u << 5)
#define FOPEN_PASSTHROUGH (1u << 7)
#define IOC_CLONE 0x8004e500u
#define IOC_BACKING_OPEN 0x4010e501u
#define IOC_BACKING_CLOSE 0x4004e502u
#define IOC_PASSTHROUGH_OPEN 0x4004e57eu

#define CHUNK (128u << 10)
#define MAX_DENTRIES 4096
#define BUCKETS 1024
#define MAX_BACKINGS 1024

struct node {                              // an inode the server told about
    struct node *next;
    uint64_t id, nlookup, attr_until;
    unsigned refs;
    struct fattr attr;
};
struct dentry { struct dentry *next; struct list lru; struct node *parent, *node; uint64_t until; char name[]; };
struct req {
    struct list link;
    struct in_header h;
    const void *a, *b; size_t an, bn;      // what follows the header
    void *out; size_t cap;
    int64_t result;                        // the answer's length, or an error
    bool sent, done, async;                // async: allocated, and nobody waits
    cond_t wake;
};
struct conn {
    lock_t lock;
    cond_t readable, started;
    unsigned refs;                         // of devices, and the mount
    unsigned ndevs;
    bool mounted, inited, dead, polled, plus;
    struct list queue, sent, devs, files, lru;
    uint64_t unique;
    uint32_t max_write;
    unsigned ndentries;
    struct node root, *nodes[BUCKETS];
    struct dentry *dentries[BUCKETS];
    struct fd *backings[MAX_BACKINGS];
};
struct dev { struct list link; struct fd *fd; struct conn *conn; };
struct file {
    struct list link;
    struct node *node;
    char *path;
    uint64_t fh;
    uint32_t open_flags;
    bool opened, dir;
    struct fd *backing;
    char *entries; size_t have, at; uint64_t next;     // of a directory
    lock_t lock;
};

static bool trace;                         // LX_FUSE=1
#define TRACE(...) do { if (trace) printk("FUSE " __VA_ARGS__); } while (0)

static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC); }
static uint64_t until(uint64_t s, uint32_t ns) {
    if (!s && !ns) return 0;
    return s > 1u << 30 ? UINT64_MAX : now() + s * 1000000000 + ns;
}

// ---- requests ----------------------------------------------------------------

static void conn_release(struct conn *c) {             // holding its lock, which it releases
    const bool last = !--c->refs;
    unlock(&c->lock);
    if (!last) return;
    for (unsigned i = 0; i < BUCKETS; i++) {
        for (struct dentry *d = c->dentries[i], *next; d; d = next) { next = d->next; free(d); }
        for (struct node *n = c->nodes[i], *next; n; n = next) { next = n->next; if (n != &c->root) free(n); }
    }
    for (unsigned i = 0; i < MAX_BACKINGS; i++) if (c->backings[i]) fd_close(c->backings[i]);
    cond_destroy(&c->readable); cond_destroy(&c->started);
    free(c);
}

// Holding the lock.
static void enqueue(struct conn *c, struct req *r, uint32_t op, uint64_t node) {
    r->h = (struct in_header) {.len = sizeof r->h + r->an + r->bn, .op = op, .unique = c->unique += 2, .node = node};
    if (current) { r->h.uid = current->euid; r->h.gid = current->egid; r->h.pid = current->tgid; }
    list_add_tail(&c->queue, &r->link);
    notify_once(&c->readable);
}

// Those that poll have to be told without the lock: they look at the queue with theirs.
static void leave(struct conn *c) {
    struct fd *wake[16]; unsigned n = 0;
    if (c->polled && !list_empty(&c->queue)) {
        struct dev *d;
        list_for_each_entry(&c->devs, d, link) {
            unsigned refs = atomic_load(&d->fd->refcount);
            while (refs && !atomic_compare_exchange_weak(&d->fd->refcount, &refs, refs + 1)) ;
            if (refs && n < 16) wake[n++] = d->fd;
        }
    }
    unlock(&c->lock);
    for (unsigned i = 0; i < n; i++) { poll_wakeup(wake[i], POLL_READ); fd_close(wake[i]); }
}

static void finish(struct req *r, int64_t result) {    // it is in no list any more
    if (r->async) { free(r); return; }
    r->result = result;
    r->done = true;
    notify(&r->wake);
}

static void abort_all(struct conn *c) {
    c->dead = true;
    struct list *lists[] = {&c->queue, &c->sent};
    for (int i = 0; i < 2; i++)
        while (!list_empty(lists[i])) {
            struct req *r = list_first_entry(lists[i], struct req, link);
            list_remove(&r->link);
            finish(r, _ECONNABORTED);
        }
    notify(&c->readable); notify(&c->started);
}

static bool dying(void) { return sigset_has(current->pending, SIGKILL_); }

static int64_t call2(struct conn *c, uint32_t op, uint64_t node, const void *a, size_t an, const void *b, size_t bn, void *out, size_t cap) {
    struct req r = {.a = a, .an = an, .b = b, .bn = bn, .out = out, .cap = cap};
    lock(&c->lock);
    while (!c->inited && !c->dead)
        if (wait_for(&c->started, &c->lock, NULL)) { unlock(&c->lock); return _EINTR; }
    if (c->dead) { unlock(&c->lock); return _ENOTCONN; }
    cond_init(&r.wake);
    enqueue(c, &r, op, node);
    if (c->polled) { leave(c); lock(&c->lock); }
    while (!r.done) {
        // Once the server has it, only the end of the process ends the wait.
        int err = r.sent ? wait_for_ignore_signals(&r.wake, &c->lock, &(struct timespec) {.tv_nsec = 200000000}) : wait_for(&r.wake, &c->lock, NULL);
        if (r.done) break;
        if ((err == _EINTR && !r.sent) || (r.sent && dying())) {
            list_remove(&r.link);
            r.result = _EINTR;
            break;
        }
    }
    unlock(&c->lock);
    cond_destroy(&r.wake);
    return r.result;
}
static int64_t call(struct conn *c, uint32_t op, uint64_t node, const void *a, size_t an, void *out, size_t cap) {
    return call2(c, op, node, a, an, NULL, 0, out, cap);
}
// For answers of one size.
static int ask(struct conn *c, uint32_t op, uint64_t node, const void *a, size_t an, const char *name, void *out, size_t size) {
    int64_t r = call2(c, op, node, a, an, name, name ? strlen(name) + 1 : 0, out, size);
    return r < 0 ? (int) r : r < (int64_t) size ? _EIO : 0;
}

// Without waiting for an answer. Holding the lock.
static void tell(struct conn *c, uint32_t op, uint64_t node, const void *a, size_t an) {
    if (c->dead) return;
    struct req *r = calloc(1, sizeof *r + an);
    if (!r) return;
    memcpy(r + 1, a, an);
    r->a = r + 1; r->an = an; r->async = true;
    enqueue(c, r, op, node);
}

// ---- nodes and names (holding the lock) -----------------------------------------

static struct node **node_slot(struct conn *c, uint64_t id) {
    struct node **at = &c->nodes[(id * 0x9e3779b97f4a7c15u) >> 54];
    while (*at && (*at)->id != id) at = &(*at)->next;
    return at;
}
static void put_node(struct conn *c, struct node *n) {
    if (--n->refs || n == &c->root) return;
    *node_slot(c, n->id) = n->next;
    tell(c, FORGET, n->id, &n->nlookup, 8);
    free(n);
}
static struct dentry **dentry_slot(struct conn *c, struct node *parent, const char *name) {
    uint64_t h = (uintptr_t) parent;
    for (const char *p = name; *p; p++) h = (h ^ (uint8_t) *p) * 0x100000001b3u;
    struct dentry **at = &c->dentries[(h * 0x9e3779b97f4a7c15u) >> 54];
    while (*at && ((*at)->parent != parent || strcmp((*at)->name, name))) at = &(*at)->next;
    return at;
}
static void drop_dentry(struct conn *c, struct node *parent, const char *name) {
    struct dentry **at = dentry_slot(c, parent, name), *d = *at;
    if (!d) return;
    *at = d->next;
    list_remove(&d->lru);
    c->ndentries--;
    struct node *n = d->node, *p = d->parent;
    free(d);
    put_node(c, n); put_node(c, p);
}
static void set_attr(struct node *n, const struct fattr *a, uint64_t s, uint32_t ns) { n->attr = *a; n->attr_until = until(s, ns); }

// What the server said about a name. The node comes with a reference.
static struct node *learn(struct conn *c, struct node *parent, const char *name, const struct entry_out *e) {
    struct node **at = node_slot(c, e->node), *n = *at;
    if (!n) {
        if (!(n = calloc(1, sizeof *n))) return NULL;
        n->id = e->node;
        *at = n;
    }
    n->nlookup++;
    n->refs++;
    set_attr(n, &e->attr, e->attr_valid, e->attr_valid_nsec);
    const uint64_t valid = until(e->entry_valid, e->entry_valid_nsec);
    struct dentry *d = *dentry_slot(c, parent, name);
    if (d && (d->node != n || !valid)) { drop_dentry(c, parent, name); d = NULL; }
    if (!valid) return n;
    if (!d) {
        if (c->ndentries >= MAX_DENTRIES) {
            struct dentry *old = list_first_entry(&c->lru, struct dentry, lru);
            drop_dentry(c, old->parent, old->name);
        }
        const size_t len = strlen(name) + 1;
        if (!(d = malloc(sizeof *d + len))) return n;
        memcpy(d->name, name, len);
        d->parent = parent; d->node = n;
        parent->refs++; n->refs++;
        d->next = NULL;
        *dentry_slot(c, parent, name) = d;
        c->ndentries++;
    } else list_remove(&d->lru);
    list_add_tail(&c->lru, &d->lru);
    d->until = valid;
    return n;
}

static void release_node(struct conn *c, struct node *n) { lock(&c->lock); put_node(c, n); leave(c); }

// fresh: the server has just been asked, so the attributes are what they are.
static struct node *lookup(struct conn *c, struct node *dir, const char *name, bool *fresh) {
    lock(&c->lock);
    struct dentry *d = *dentry_slot(c, dir, name);
    if (d && d->until > now()) {
        list_remove(&d->lru); list_add_tail(&c->lru, &d->lru);
        struct node *n = d->node;
        n->refs++;
        unlock(&c->lock);
        *fresh = false;
        return n;
    }
    unlock(&c->lock);
    struct entry_out e;
    int err = ask(c, LOOKUP, dir->id, NULL, 0, name, &e, sizeof e);
    if (!err && !e.node) err = _ENOENT;
    lock(&c->lock);
    struct node *n = NULL;
    if (err == _ENOENT) drop_dentry(c, dir, name);
    if (!err && !(n = learn(c, dir, name, &e))) err = _ENOMEM;
    leave(c);
    *fresh = true;
    return err ? ERR_PTR(err) : n;
}

// last: walk to its directory only, and this is its name.
static struct node *walk(struct conn *c, const char *path, char *last, bool *fresh) {
    struct node *n = &c->root;
    bool asked = false;
    char name[MAX_NAME + 1] = "";
    int err = 0;
    if (last) *last = 0;
    while (path_next_component(&path, name, &err)) {
        if (last && !*path) { strcpy(last, name); break; }
        struct node *next = lookup(c, n, name, &asked);
        if (n != &c->root) release_node(c, n);
        if (IS_ERR(next)) return next;
        n = next;
    }
    if (n == &c->root) { lock(&c->lock); n->refs++; unlock(&c->lock); }
    if (last && !*last && !err) err = _EBUSY;          // the root
    if (err < 0) { release_node(c, n); return ERR_PTR(err); }
    if (fresh) *fresh = asked;
    return n;
}

static void fill(struct mount *m, struct node *n, struct statbuf *s) {
    const struct fattr *a = &n->attr;
    *s = (struct statbuf) {.dev = dev_make(0, 64 + m->id % 190), .inode = a->ino, .mode = a->mode, .nlink = a->nlink, .uid = a->uid, .gid = a->gid,
        .rdev = a->rdev, .size = a->size, .blksize = a->blksize ? a->blksize : 4096, .blocks = a->blocks, .atime = a->atime, .atime_nsec = a->atime_nsec,
        .mtime = a->mtime, .mtime_nsec = a->mtime_nsec, .ctime = a->ctime, .ctime_nsec = a->ctime_nsec};
}

static int node_stat(struct mount *m, struct node *n, const struct file *f, bool fresh, struct statbuf *s) {
    struct conn *c = m->data;
    lock(&c->lock);
    const bool valid = fresh || n->attr_until > now();
    if (valid) fill(m, n, s);
    unlock(&c->lock);
    if (valid) return 0;
    struct { uint32_t flags, pad; uint64_t fh; } in = {0};
    if (f && f->opened && !f->dir) { in.flags = 1; in.fh = f->fh; }
    struct attr_out o;
    int err = ask(c, GETATTR, n->id, &in, sizeof in, NULL, &o, sizeof o);
    if (err) return err;
    lock(&c->lock);
    set_attr(n, &o.attr, o.valid, o.valid_nsec);
    fill(m, n, s);
    unlock(&c->lock);
    return 0;
}

// ---- the filesystem ----------------------------------------------------------------

static const struct fd_ops fuse_fdops;

static int fuse_stat(struct mount *m, const char *path, struct statbuf *s) {
    bool fresh;
    struct node *n = walk(m->data, path, NULL, &fresh);
    if (IS_ERR(n)) return PTR_ERR(n);
    int err = node_stat(m, n, NULL, fresh, s);
    release_node(m->data, n);
    return err;
}

static struct fd *fuse_open(struct mount *m, const char *path, int flags, int mode) {
    struct conn *c = m->data;
    bool fresh = false;
    struct open_out o = {0};
    struct node *n = NULL;
    bool opened = false;
    int err = 0;
    const uint32_t how = flags & ~(O_CREAT_ | O_EXCL_ | O_NOCTTY_ | O_CLOEXEC_);
    if (flags & O_CREAT_) {
        char name[MAX_NAME + 1];
        struct node *dir = walk(c, path, name, NULL);
        if (IS_ERR(dir)) return ERR_PTR(PTR_ERR(dir));
        n = lookup(c, dir, name, &fresh);
        if (!IS_ERR(n) && flags & O_EXCL_) { release_node(c, n); n = ERR_PTR(_EEXIST); }
        if (n == ERR_PTR(_ENOENT)) {
            const uint32_t in[4] = {how | O_CREAT_, S_IFREG | (mode & 07777)};
            struct { struct entry_out e; struct open_out o; } made;
            err = ask(c, CREATE, dir->id, in, sizeof in, name, &made, sizeof made);
            if (!err) {
                lock(&c->lock);
                n = learn(c, dir, name, &made.e);
                leave(c);
                if (!n) n = ERR_PTR(_ENOMEM);
                o = made.o;
                opened = true;
            } else n = ERR_PTR(err);
        }
        release_node(c, dir);
    } else n = walk(c, path, NULL, &fresh);
    if (IS_ERR(n)) return ERR_PTR(PTR_ERR(n));

    const bool dir = S_ISDIR(n->attr.mode) || n == &c->root;
    if (!opened && !(flags & O_PATH_) && (dir || S_ISREG(n->attr.mode)) && !(dir && flags & (O_WRONLY_ | O_RDWR_))) {
        const uint32_t in[2] = {how};
        err = ask(c, dir ? OPENDIR : OPEN, n->id, in, sizeof in, NULL, &o, sizeof o);
        if (err == _ENOSYS) err = 0; else opened = !err;
    }
    struct file *f = err ? NULL : calloc(1, sizeof *f);
    struct fd *fd = f ? fd_create(&fuse_fdops) : NULL;
    if (!fd) {
        free(f);
        release_node(c, n);
        return ERR_PTR(err ? err : _ENOMEM);
    }
    f->node = n; f->path = strdup(path); f->fh = o.fh; f->open_flags = how; f->opened = opened; f->dir = dir;
    lock_init(&f->lock);
    fd->real_fd = -1;
    fd->data = f;
    lock(&c->lock);
    if (opened && !dir && o.backing > 0 && o.backing < MAX_BACKINGS && c->backings[o.backing]) {
        f->backing = c->backings[o.backing];
        if (o.flags & FOPEN_PASSTHROUGH) fd_retain(f->backing);
        else c->backings[o.backing] = NULL;            // Android's way: for this file only
    }
    list_add(&c->files, &f->link);
    unlock(&c->lock);
    return fd;
}

static int fuse_close(struct fd *fd) {
    struct file *f = fd->data;
    struct conn *c = fd->mount->data;
    lock(&c->lock);
    list_remove(&f->link);
    if (f->opened) {
        struct { uint64_t fh; uint32_t flags, release_flags; uint64_t owner; } in = {f->fh, f->open_flags};
        tell(c, f->dir ? RELEASEDIR : RELEASE, f->node->id, &in, sizeof in);
    }
    put_node(c, f->node);
    leave(c);
    if (f->backing) fd_close(f->backing);
    if (fd->real_fd >= 0) { close(fd->real_fd); fd->real_fd = -1; }
    free(f->entries); free(f->path); free(f);
    return 0;
}

static int fuse_fstat(struct fd *fd, struct statbuf *s) {
    struct file *f = fd->data;
    return node_stat(fd->mount, f->node, f, false, s);
}
static int fuse_getpath(struct fd *fd, char *buf) {
    struct file *f = fd->data;
    struct conn *c = fd->mount->data;
    lock(&c->lock);
    strcpy(buf, f->path);
    unlock(&c->lock);
    return 0;
}

static int change(struct mount *m, struct node *n, struct file *f, struct setattr_in *in) {
    struct conn *c = m->data;
    if (f && f->opened && !f->dir) { in->valid |= 64; in->fh = f->fh; }
    struct attr_out o;
    int err = ask(c, SETATTR, n->id, in, sizeof *in, NULL, &o, sizeof o);
    if (err) return err;
    lock(&c->lock);
    set_attr(n, &o.attr, o.valid, o.valid_nsec);
    unlock(&c->lock);
    return 0;
}
static int change_path(struct mount *m, const char *path, struct setattr_in *in) {
    struct node *n = walk(m->data, path, NULL, NULL);
    if (IS_ERR(n)) return PTR_ERR(n);
    int err = change(m, n, NULL, in);
    release_node(m->data, n);
    return err;
}
static struct setattr_in from_attr(struct attr a) {
    switch (a.type) {
        case attr_uid: return (struct setattr_in) {.valid = 2, .uid = a.uid};
        case attr_gid: return (struct setattr_in) {.valid = 4, .gid = a.gid};
        case attr_mode: return (struct setattr_in) {.valid = 1, .mode = a.mode};
        default: return (struct setattr_in) {.valid = 8, .size = a.size};
    }
}
static struct setattr_in from_times(struct timespec at, struct timespec mt) {
    struct setattr_in in = {.atime = at.tv_sec, .mtime = mt.tv_sec, .atime_nsec = at.tv_nsec, .mtime_nsec = mt.tv_nsec};
    if (at.tv_nsec == UTIME_NOW) { in.valid |= 16 | 128; in.atime = in.atime_nsec = 0; } else if (at.tv_nsec != UTIME_OMIT) in.valid |= 16;
    if (mt.tv_nsec == UTIME_NOW) { in.valid |= 32 | 256; in.mtime = in.mtime_nsec = 0; } else if (mt.tv_nsec != UTIME_OMIT) in.valid |= 32;
    return in;
}
static int fuse_setattr(struct mount *m, const char *path, struct attr a) { struct setattr_in in = from_attr(a); return change_path(m, path, &in); }
static int fuse_fsetattr(struct fd *fd, struct attr a) { struct setattr_in in = from_attr(a); struct file *f = fd->data; return change(fd->mount, f->node, f, &in); }
static int fuse_utime(struct mount *m, const char *path, struct timespec a, struct timespec b, bool UNUSED(follow)) {
    struct setattr_in in = from_times(a, b);
    return change_path(m, path, &in);
}
static int fuse_futime(struct fd *fd, struct timespec a, struct timespec b) {
    struct setattr_in in = from_times(a, b);
    struct file *f = fd->data;
    return change(fd->mount, f->node, f, &in);
}

// Something with a name in a directory.
static int in_dir(struct mount *m, const char *path, uint32_t op, const void *a, size_t an, const char *more) {
    struct conn *c = m->data;
    char name[MAX_NAME + 1], *both = NULL;
    struct node *dir = walk(c, path, name, NULL);
    if (IS_ERR(dir)) return PTR_ERR(dir);
    const bool makes = op == MKDIR || op == MKNOD || op == SYMLINK || op == LINK;
    const size_t n = strlen(name) + 1, k = more ? strlen(more) + 1 : 0;
    struct entry_out e;
    int64_t r = _ENOMEM;
    if ((both = malloc(n + k))) {
        memcpy(both, name, n);
        if (k) memcpy(both + n, more, k);
        r = call2(c, op, dir->id, a, an, both, n + k, makes ? &e : NULL, makes ? sizeof e : 0);
        free(both);
    }
    if (makes && r >= 0) r = r < (int64_t) sizeof e ? _EIO : 0;
    lock(&c->lock);
    if (makes && !r) { struct node *made = learn(c, dir, name, &e); if (made) put_node(c, made); }
    if (!makes) drop_dentry(c, dir, name);
    dir->attr_until = 0;
    put_node(c, dir);
    leave(c);
    return r < 0 ? (int) r : 0;
}
static int fuse_mkdir(struct mount *m, const char *path, mode_t_ mode) { const uint32_t in[2] = {mode}; return in_dir(m, path, MKDIR, in, sizeof in, NULL); }
static int fuse_mknod(struct mount *m, const char *path, mode_t_ mode, dev_t_ dev) { const uint32_t in[4] = {mode, dev}; return in_dir(m, path, MKNOD, in, sizeof in, NULL); }
static int fuse_symlink(struct mount *m, const char *target, const char *link) { return in_dir(m, link, SYMLINK, NULL, 0, target); }
static int fuse_unlink(struct mount *m, const char *path) { return in_dir(m, path, UNLINK, NULL, 0, NULL); }
static int fuse_rmdir(struct mount *m, const char *path) { return in_dir(m, path, RMDIR, NULL, 0, NULL); }
static int fuse_link(struct mount *m, const char *src, const char *dst) {
    struct node *n = walk(m->data, src, NULL, NULL);
    if (IS_ERR(n)) return PTR_ERR(n);
    int err = in_dir(m, dst, LINK, &n->id, 8, NULL);
    release_node(m->data, n);
    return err;
}

static int fuse_rename(struct mount *m, const char *src, const char *dst) {
    struct conn *c = m->data;
    char from[MAX_NAME + 1], to[MAX_NAME + 1], both[2 * MAX_NAME + 2];
    struct node *a = walk(c, src, from, NULL);
    if (IS_ERR(a)) return PTR_ERR(a);
    struct node *b = walk(c, dst, to, NULL);
    if (IS_ERR(b)) { release_node(c, a); return PTR_ERR(b); }
    const size_t n = strlen(from) + 1, k = strlen(to) + 1;
    memcpy(both, from, n); memcpy(both + n, to, k);
    int64_t r = call2(c, RENAME, a->id, &b->id, 8, both, n + k, NULL, 0);
    lock(&c->lock);
    drop_dentry(c, a, from); drop_dentry(c, b, to);
    a->attr_until = b->attr_until = 0;
    if (r >= 0) {                          // open files have moved along
        const size_t len = strlen(src);
        struct file *f;
        list_for_each_entry(&c->files, f, link)
            if (!strncmp(f->path, src, len) && (!f->path[len] || f->path[len] == '/')) {
                char *moved = malloc(strlen(dst) + strlen(f->path + len) + 1);
                if (!moved) continue;
                strcpy(moved, dst); strcat(moved, f->path + len);
                free(f->path);
                f->path = moved;
            }
    }
    put_node(c, a); put_node(c, b);
    leave(c);
    return r < 0 ? (int) r : 0;
}

static ssize_t fuse_readlink(struct mount *m, const char *path, char *buf, size_t size) {
    struct node *n = walk(m->data, path, NULL, NULL);
    if (IS_ERR(n)) return PTR_ERR(n);
    char target[MAX_PATH];
    int64_t r = S_ISLNK(n->attr.mode) ? call(m->data, READLINK, n->id, NULL, 0, target, sizeof target) : _EINVAL;
    release_node(m->data, n);
    if (r < 0) return r;
    if ((size_t) r > size) r = size;
    memcpy(buf, target, r);
    return r;
}

static int fuse_statfs(struct mount *m, struct statfsbuf *s) {
    struct { uint64_t blocks, bfree, bavail, files, ffree; uint32_t bsize, namelen, frsize, spare[7]; } o;
    int err = ask(m->data, STATFS, 1, NULL, 0, NULL, &o, sizeof o);
    if (err) return err;
    s->bsize = o.bsize; s->frsize = o.frsize; s->blocks = o.blocks; s->bfree = o.bfree; s->bavail = o.bavail;
    s->files = o.files; s->ffree = o.ffree; s->namelen = o.namelen;
    return 0;
}

// The server decides who may do what, when it is done. access() asks it beforehand.
static int fuse_permission(struct mount *UNUSED(m), const char *UNUSED(path), struct statbuf *s, int check) {
    return check & AC_X && S_ISREG(s->mode) && !(s->mode & 0111) ? _EACCES : 0;
}
static int fuse_access(struct mount *m, const char *path, int check) {
    struct node *n = walk(m->data, path, NULL, NULL);
    if (IS_ERR(n)) return PTR_ERR(n);
    const uint32_t in[2] = {check};
    int64_t r = call(m->data, ACCESS, n->id, in, sizeof in, NULL, 0);
    release_node(m->data, n);
    return r == _ENOSYS || r >= 0 ? 0 : (int) r;
}

// ---- open files --------------------------------------------------------------------

static ssize_t fuse_pread(struct fd *fd, void *buf, size_t size, off_t off) {
    struct file *f = fd->data;
    if (f->dir) return _EISDIR;
    if (!f->opened) return _EBADF;
    if (f->backing) return f->backing->ops->pread(f->backing, buf, size, off);
    size_t done = 0;
    while (done < size) {
        const uint32_t n = size - done < CHUNK ? size - done : CHUNK;
        struct rw_in in = {.fh = f->fh, .offset = off + done, .size = n, .flags = f->open_flags};
        int64_t r = call(fd->mount->data, READ, f->node->id, &in, sizeof in, (char *) buf + done, n);
        if (r < 0) return done ? (ssize_t) done : r;
        done += r;
        if (r < n) break;
    }
    return done;
}
static ssize_t fuse_pwrite(struct fd *fd, const void *buf, size_t size, off_t off) {
    struct file *f = fd->data;
    struct conn *c = fd->mount->data;
    if (!f->opened) return _EBADF;
    size_t done = 0;
    int64_t r = 0;
    if (f->backing) done = r = f->backing->ops->pwrite(f->backing, buf, size, off);
    else while (done < size) {
        const uint32_t most = c->max_write < CHUNK ? c->max_write : CHUNK, n = size - done < most ? size - done : most;
        struct rw_in in = {.fh = f->fh, .offset = off + done, .size = n, .flags = f->open_flags};
        uint32_t out[2];
        r = call2(c, WRITE, f->node->id, &in, sizeof in, (const char *) buf + done, n, out, sizeof out);
        if (r >= 0) r = r < (int64_t) sizeof out || out[0] > n ? _EIO : out[0];
        if (r <= 0) break;
        done += r;
    }
    lock(&c->lock);
    f->node->attr_until = 0;
    unlock(&c->lock);
    return r < 0 && (f->backing || !done) ? r : (ssize_t) done;
}
static int64_t size_now(struct fd *fd) {
    struct statbuf s;
    int err = fuse_fstat(fd, &s);
    return err ? err : (int64_t) s.size;
}
static ssize_t fuse_read(struct fd *fd, void *buf, size_t size) {
    ssize_t r = fuse_pread(fd, buf, size, fd->offset);
    if (r > 0) fd->offset += r;
    return r;
}
static ssize_t fuse_write(struct fd *fd, const void *buf, size_t size) {
    if (fd->flags & O_APPEND_) {
        int64_t end = size_now(fd);
        if (end < 0) return end;
        fd->offset = end;
    }
    ssize_t r = fuse_pwrite(fd, buf, size, fd->offset);
    if (r > 0) fd->offset += r;
    return r;
}
static void fuse_seekdir(struct fd *fd, unsigned long at) {
    struct file *f = fd->data;
    lock(&f->lock);
    f->next = at; f->have = f->at = 0;
    unlock(&f->lock);
}
static unsigned long fuse_telldir(struct fd *fd) { return ((struct file *) fd->data)->next; }
static off_t_ fuse_lseek(struct fd *fd, off_t_ off, int whence) {
    struct file *f = fd->data;
    if (f->dir) {
        if (whence != LSEEK_SET || off < 0) return _EINVAL;
        fuse_seekdir(fd, off);
        return off;
    }
    int64_t size = whence == LSEEK_END ? size_now(fd) : 0;
    if (size < 0) return size;
    int err = generic_seek(fd, off, whence, size);
    return err < 0 ? err : (off_t_) fd->offset;
}
static int fuse_readdir(struct fd *fd, struct dir_entry *entry) {
    struct file *f = fd->data;
    struct conn *c = fd->mount->data;
    if (!f->dir) return _ENOTDIR;
    lock(&f->lock);
    const size_t skip = c->plus ? sizeof(struct entry_out) : 0;
    int64_t r = 0;
    for (;;) {
        if (f->at >= f->have) {
            if (!f->entries && !(f->entries = malloc(CHUNK / 4))) { r = _ENOMEM; break; }
            struct rw_in in = {.fh = f->fh, .offset = f->next, .size = CHUNK / 4, .flags = f->open_flags};
            r = call(c, c->plus ? READDIRPLUS : READDIR, f->node->id, &in, sizeof in, f->entries, CHUNK / 4);
            f->at = 0; f->have = r > 0 ? r : 0;
            if (r <= 0) break;
        }
        const struct dirent_ *d = (void *) (f->entries + f->at + skip);
        const size_t left = f->have - f->at;
        if (left < skip + sizeof *d || left < skip + sizeof *d + d->namelen || !d->namelen) { f->at = f->have = 0; r = _EIO; break; }
        const char *start = f->entries + f->at;
        f->at += (skip + sizeof *d + d->namelen + 7) & ~(size_t) 7;
        f->next = d->off;
        const bool fits = d->namelen < sizeof entry->name;
        if (fits) {
            memcpy(entry->name, d->name, d->namelen); entry->name[d->namelen] = 0;
            entry->inode = d->ino; entry->type = d->type;
        }
        const struct entry_out *e = (void *) start;
        if (skip && e->node) {             // counts as a lookup, but for . and ..
            char name[MAX_NAME + 1];
            if (d->namelen <= MAX_NAME) {
                memcpy(name, d->name, d->namelen); name[d->namelen] = 0;
                if (strcmp(name, ".") && strcmp(name, "..")) {
                    lock(&c->lock);
                    struct node *n = learn(c, f->node, name, e);
                    if (n) put_node(c, n);
                    leave(c);
                }
            }
        }
        if (fits) { r = 1; break; }
    }
    unlock(&f->lock);
    return r;
}
static int fuse_fsync(struct fd *fd) {
    struct file *f = fd->data;
    if (!f->opened) return 0;
    struct { uint64_t fh; uint32_t flags, pad; } in = {f->fh};
    int64_t r = call(fd->mount->data, f->dir ? FSYNCDIR : FSYNC, f->node->id, &in, sizeof in, NULL, 0);
    return r == _ENOSYS || r >= 0 ? 0 : (int) r;
}
static int fuse_mmap(struct fd *fd, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags) {
    struct file *f = fd->data;
    if (f->dir || !f->opened) return _ENODEV;
    if (f->backing) return f->backing->ops->mmap ? f->backing->ops->mmap(f->backing, mem, start, pages, offset, prot, flags) : _ENODEV;
    // Without a file behind it: a copy, which is not written back.
    if (flags & MMAP_SHARED && fd->flags & (O_RDWR_ | O_WRONLY_)) return _ENODEV;
    lock(&f->lock);
    if (fd->real_fd < 0) {
        const char *tmp = getenv("TMPDIR");
        char name[1024]; snprintf(name, sizeof name, "%s/fuse.XXXXXX", tmp ? tmp : "/tmp");
        if ((fd->real_fd = mkstemp(name)) >= 0) unlink(name);
    }
    char *buf = malloc(CHUNK);
    int err = fd->real_fd < 0 || !buf ? _ENOMEM : 0;
    for (off_t at = 0; !err;) {
        ssize_t n = fuse_pread(fd, buf, CHUNK, at);
        if (n < 0) err = n;
        if (n <= 0) break;
        if (pwrite(fd->real_fd, buf, n, at) != n) err = _EIO;
        at += n;
    }
    free(buf);
    unlock(&f->lock);
    return err ? err : realfs_mmap(fd, mem, start, pages, offset, prot, flags);
}

static const struct fd_ops fuse_fdops = {
    .read = fuse_read, .write = fuse_write, .pread = fuse_pread, .pwrite = fuse_pwrite, .lseek = fuse_lseek, .readdir = fuse_readdir,
    .telldir = fuse_telldir, .seekdir = fuse_seekdir, .mmap = fuse_mmap, .fsync = fuse_fsync,
};

// ---- mounting ------------------------------------------------------------------------

static struct dev_ops *device(void) { return &fuse_dev; }

static int fuse_mount(struct mount *m) {
    const char *at = strstr(m->info, "fd=");
    if (!at) return _EINVAL;
    struct fd *fd = f_get_retain(atoi(at + 3));
    if (!fd) return _EBADF;
    int err = _EINVAL;
    if (fd->ops == &device()->fd) {
        struct conn *c = ((struct dev *) fd->data)->conn;
        lock(&c->lock);
        if (!c->mounted && !c->dead) {
            c->mounted = true;
            c->refs++;
            m->data = c;
            const struct init_in in = {.major = 7, .minor = 40, .max_readahead = CHUNK, .flags2 = F2_PASSTHROUGH,
                .flags = F_ASYNC_READ | F_BIG_WRITES | F_READDIRPLUS | F_PARALLEL_DIROPS | F_MAX_PAGES | F_INIT_EXT | F_PASSTHROUGH_ANDROID};
            tell(c, INIT, 0, &in, sizeof in);
            err = 0;
        }
        leave(c);
    }
    fd_close(fd);
    return err;
}
static int fuse_umount(struct mount *m) {
    struct conn *c = m->data;
    lock(&c->lock);
    abort_all(c);
    conn_release(c);
    return 0;
}
void fuse_abort(struct mount *m) {
    struct conn *c = m->data;
    lock(&c->lock);
    abort_all(c);
    unlock(&c->lock);
}

const struct fs_ops fusefs = {
    .name = "fuse", .magic = 0x65735546, .mount = fuse_mount, .umount = fuse_umount, .statfs = fuse_statfs, .open = fuse_open, .close = fuse_close,
    .readlink = fuse_readlink, .link = fuse_link, .unlink = fuse_unlink, .rmdir = fuse_rmdir, .rename = fuse_rename, .symlink = fuse_symlink,
    .mknod = fuse_mknod, .mkdir = fuse_mkdir, .stat = fuse_stat, .fstat = fuse_fstat, .setattr = fuse_setattr, .fsetattr = fuse_fsetattr,
    .utime = fuse_utime, .futime = fuse_futime, .getpath = fuse_getpath, .permission = fuse_permission, .access = fuse_access,
};

// ---- /dev/fuse -------------------------------------------------------------------------

static int dev_open_(int UNUSED(major), int minor, struct fd *fd) {
    if (minor != FUSE_MINOR) return _ENXIO;
    trace = getenv("LX_FUSE") != NULL;
    TRACE("%d opens\n", current->pid);
    struct conn *c = calloc(1, sizeof *c);
    struct dev *d = calloc(1, sizeof *d);
    if (!c || !d) { free(c); free(d); return _ENOMEM; }
    lock_init(&c->lock); cond_init(&c->readable); cond_init(&c->started);
    list_init(&c->queue); list_init(&c->sent); list_init(&c->devs); list_init(&c->files); list_init(&c->lru);
    c->refs = c->ndevs = 1;
    c->max_write = 4096;
    c->root = (struct node) {.id = 1, .refs = 1, .attr = {.ino = 1, .mode = S_IFDIR | 0755}};
    *node_slot(c, 1) = &c->root;
    d->fd = fd; d->conn = c;
    list_add(&c->devs, &d->link);
    fd->data = d;
    return 0;
}
static void detach(struct dev *d) {
    struct conn *c = d->conn;
    lock(&c->lock);
    list_remove(&d->link);
    if (!--c->ndevs) abort_all(c);         // nobody answers any more
    conn_release(c);
}
static int dev_close(struct fd *fd) {
    struct dev *d = fd->data;
    if (!d) return 0;
    detach(d);
    free(d);
    return 0;
}

static ssize_t dev_read(struct fd *fd, void *buf, size_t size) {
    struct conn *c = ((struct dev *) fd->data)->conn;
    lock(&c->lock);
    for (;;) {
        if (c->dead || !c->mounted) TRACE("%d read: %s\n", current->pid, c->dead ? "over" : "not mounted");
        if (c->dead) { unlock(&c->lock); return _ENODEV; }
        if (!c->mounted) { unlock(&c->lock); return _EPERM; }
        if (list_empty(&c->queue)) {
            int err = fd->flags & O_NONBLOCK_ ? _EAGAIN : wait_for(&c->readable, &c->lock, NULL);
            if (!err) continue;
            if (!list_empty(&c->queue)) notify_once(&c->readable);     // it was for this one
            if (err != _EAGAIN) TRACE("%d read %d\n", current->pid, err);
            unlock(&c->lock);
            return err;
        }
        struct req *r = list_first_entry(&c->queue, struct req, link);
        list_remove(&r->link);
        const size_t n = r->h.len;
        if (n > size) { finish(r, _EIO); continue; }
        char *p = buf;
        memcpy(p, &r->h, sizeof r->h); p += sizeof r->h;
        if (r->an) memcpy(p, r->a, r->an);
        if (r->bn) memcpy(p + r->an, r->b, r->bn);
        TRACE("%d < #%llu op %u node %llx %.60s\n", current->pid, (unsigned long long) r->h.unique, r->h.op, (unsigned long long) r->h.node, r->bn && r->h.op != WRITE ? (const char *) r->b : "");
        if (r->h.op == FORGET) free(r);    // has no answer
        else { r->sent = true; list_add_tail(&c->sent, &r->link); }
        unlock(&c->lock);
        return n;
    }
}

static void init_done(struct conn *c, const void *body, size_t n) {
    struct init_out o = {0};
    memcpy(&o, body, n < sizeof o ? n : sizeof o);
    c->max_write = o.max_write < 4096 ? 4096 : o.max_write;
    c->plus = o.flags & F_READDIRPLUS;
    c->inited = true;
    notify(&c->started);
}

static int notified(struct conn *c, int code, const char *body, size_t n) {
    uint64_t w[3] = {0};
    memcpy(w, body, n < sizeof w ? n : sizeof w);
    struct node *parent = NULL;
    size_t at = 0;
    switch (code) {
        case INVAL_INODE: {
            struct node *i = *node_slot(c, w[0]);
            if (!i) return _ENOENT;
            i->attr_until = 0;
            return 0;
        }
        case INVAL_ENTRY: at = 16; break;              // parent, length, flags
        case DELETE: at = 24; break;                   // parent, child, length, padding
        default: return _EINVAL;
    }
    if (n <= at || n - at > MAX_NAME + 1) return _EINVAL;
    char name[MAX_NAME + 2] = "";
    memcpy(name, body + at, n - at);
    parent = *node_slot(c, w[0]);
    if (!parent || !*dentry_slot(c, parent, name)) return _ENOENT;
    parent->attr_until = 0;
    drop_dentry(c, parent, name);
    return 0;
}

static ssize_t dev_write(struct fd *fd, const void *buf, size_t size) {
    struct conn *c = ((struct dev *) fd->data)->conn;
    struct out_header h;
    if (size < sizeof h) return _EINVAL;
    memcpy(&h, buf, sizeof h);
    if (h.len != size) return _EINVAL;
    const char *body = (const char *) buf + sizeof h;
    const size_t n = size - sizeof h;
    int err = 0;
    TRACE("%d > #%llu %d, %zu bytes\n", current->pid, (unsigned long long) h.unique, h.error, n);
    lock(&c->lock);
    if (!h.unique) err = notified(c, h.error, body, n);
    else {
        struct req *r, *found = NULL;
        list_for_each_entry(&c->sent, r, link) if (r->h.unique == h.unique) { found = r; break; }
        if (!found) err = _ENOENT;         // given up
        else {
            list_remove(&found->link);
            if (found->h.op == INIT) { if (h.error) abort_all(c); else init_done(c, body, n); }
            if (!h.error && found->out) memcpy(found->out, body, n < found->cap ? n : found->cap);
            finish(found, h.error ? (h.error < 0 && h.error > -4096 ? h.error : _EIO) : n > found->cap && found->out ? (int64_t) found->cap : (int64_t) n);
        }
    }
    leave(c);
    return err ? err : (ssize_t) size;
}

static int dev_poll(struct fd *fd) {
    struct conn *c = ((struct dev *) fd->data)->conn;
    lock(&c->lock);
    c->polled = true;
    int ready = POLL_WRITE | (c->dead ? POLL_ERR : list_empty(&c->queue) ? 0 : POLL_READ);
    unlock(&c->lock);
    return ready;
}

static ssize_t dev_ioctl_size(int cmd) {
    switch ((uint32_t) cmd) {
        case IOC_CLONE: case IOC_BACKING_CLOSE: case IOC_PASSTHROUGH_OPEN: return 4;
        case IOC_BACKING_OPEN: return 16;
        default: return -1;
    }
}
static int dev_ioctl(struct fd *fd, int cmd, void *arg) {
    struct dev *d = fd->data;
    struct conn *c = d->conn;
    uint32_t n; memcpy(&n, arg, 4);
    TRACE("%d ioctl %x %d\n", current->pid, cmd, n);
    if ((uint32_t) cmd == IOC_BACKING_CLOSE) {
        lock(&c->lock);
        struct fd *file = n && n < MAX_BACKINGS ? c->backings[n] : NULL;
        if (file) c->backings[n] = NULL;
        unlock(&c->lock);
        if (!file) return _ENOENT;
        fd_close(file);
        return 0;
    }
    struct fd *other = f_get_retain(n);
    if (!other) return _EBADF;
    if ((uint32_t) cmd == IOC_CLONE) {     // another way in to what that one serves
        if (other->ops != fd->ops || other == fd) { fd_close(other); return _EINVAL; }
        struct conn *to = ((struct dev *) other->data)->conn;
        lock(&to->lock); to->refs++; to->ndevs++; unlock(&to->lock);
        detach(d);
        lock(&to->lock); d->conn = to; list_add(&to->devs, &d->link); unlock(&to->lock);
        fd_close(other);
        return 0;
    }
    if (!other->ops->pread || !other->ops->pwrite || !S_ISREG(other->type)) { fd_close(other); return _EOPNOTSUPP; }
    lock(&c->lock);
    int id = 1;
    while (id < MAX_BACKINGS && c->backings[id]) id++;
    if (id < MAX_BACKINGS) c->backings[id] = other;
    unlock(&c->lock);
    if (id < MAX_BACKINGS) return id;
    fd_close(other);
    return _ENOSPC;
}

struct dev_ops fuse_dev = {
    .open = dev_open_,
    .fd = {.read = dev_read, .write = dev_write, .poll = dev_poll, .ioctl_size = dev_ioctl_size, .ioctl = dev_ioctl, .close = dev_close},
};
