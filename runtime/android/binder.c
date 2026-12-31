// The binder driver: /dev/binder, /dev/hwbinder and /dev/vndbinder.
//
// Every process that opens one has nodes (its own objects), refs (numbered
// handles to others' objects), threads and a buffer that only the driver writes
// to. All processes live in one address space, so a message is copied once,
// from the sender straight to the receiver's buffer, of which the driver keeps
// a writable view.
//
// One lock guards everything here. User memory and descriptor tables are never
// touched while it is held, as their locks are taken around calls into here
// (mmap, close, poll).
#include <errno.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "kernel/calls.h"
#include "platform/platform.h"
#include "platform/guest_memory.h"
#include "kernel/task.h"
#include "kernel/rest.h"
#include "fs/dev.h"
#include "fs/poll.h"
#include "android/binder.h"
#include "android/stacks.h"
#include "android/binder_abi.h"
#include "android/selinux.h"

#define ALIGN8(n) (((n) + 7) & ~7ull)
#define MAX_BUFFER (4u << 20)

static lock_t big = LOCK_INITIALIZER;
static bool trace;

struct work {
    struct list link;                      // empty when not queued
    enum { W_TXN, W_NODE, W_COMPLETE, W_ERROR, W_DEAD, W_DEAD_AND_CLEAR, W_CLEAR } type;
};

struct context { struct node *manager; uid_t_ uid; bool claimed; };

struct table { struct entry **slots; unsigned size, count; };      // by a 64-bit key, not 0

struct node {
    struct work work;                      // tell the owner about its references
    struct proc *proc;                     // NULL: dead, kept by its refs
    uint64_t ptr, cookie;
    int internal_strong, local_strong, local_weak;
    bool has_strong, has_weak, pending_strong, pending_weak;
    bool accepts_fds, wants_secctx;
    bool busy;                             // a one-way call was delivered; the next ones wait in async
    struct list async, refs;
};
struct death { struct work work; uint64_t cookie; };
struct ref {
    struct proc *proc;
    struct node *node;
    struct list link;                      // in node->refs
    uint32_t handle;
    int strong, weak;
    struct death *death;
};
struct buffer {
    struct list link;                      // by address
    uint64_t at, size;
    bool free, user_may_free, async, delivered;
    struct txn *txn;
    struct node *target;
    uint64_t data_size, offsets_size;
};
struct fixup { uint32_t at; struct fd *fd; };
struct txn {
    struct work work;
    struct thread *from, *to;
    struct txn *from_parent, *to_parent;   // the stacks of calls of both threads
    struct proc *to_proc;
    struct buffer *buffer;
    uint32_t code, flags, euid;
    pid_t_ pid;
    uint64_t secctx;                       // address, for the receiver
    unsigned nfixups;
    struct fixup *fixups;                  // descriptors to install when received
};
struct thread {
    struct list link, waiting;             // in proc->threads, proc->waiting
    struct proc *proc;
    pid_t_ tid;
    enum { REGISTERED = 1, ENTERED = 2, EXITED = 4, INVALID = 8, POLLS = 32 } looper;
    struct list todo;
    bool ready;                            // todo has something worth returning for
    struct txn *stack;
    struct { struct work work; uint32_t cmd; } failed, reply_failed;
    cond_t wake;
    bool gone;
    bool must_return;                     // from its read, even with nothing
    int users;
    pid_t_ rests;                          // without a host thread: to be called, too
    struct extended_error error;
};
struct proc {
    struct list link;                      // in procs
    struct context *context;
    pid_t_ pid;
    struct fd *fd;
    int refcount;                          // the descriptor's, and one per call in progress
    int waking;                            // poll_wakeup() of fd is running
    cond_t idle;
    bool dead, frozen, frozen_sync;
    struct table nodes, refs_by_node;
    struct ref **refs;                     // by handle
    unsigned nrefs;
    struct list threads, waiting, todo, dead_seen;
    unsigned max_threads, requested, started;
    char *view;                            // the driver's view of the buffer
    uint64_t base, size, async_room;       // base: the process's address of it
    struct list buffers;
};
static struct list procs = LIST_INITIALIZER(procs);
static struct context contexts[3];

// ---- leaving the lock ------------------------------------------------------

// What must be done without it, when it is released.
static __thread struct proc *wake_later[16];
static __thread unsigned nwake;
static __thread struct fd **close_later;
static __thread unsigned nclose, close_room;

static void close_fd_later(struct fd *fd) {
    if (nclose == close_room) {
        close_room = close_room ? close_room * 2 : 16;
        close_later = realloc(close_later, close_room * sizeof *close_later);
        if (!close_later) abort();
    }
    close_later[nclose++] = fd;
}
static void poll_wake_later(struct proc *p) {
    for (unsigned i = 0; i < nwake; i++) if (wake_later[i] == p) return;
    if (nwake == sizeof wake_later / sizeof *wake_later || !p->fd) return;
    p->waking++;
    wake_later[nwake++] = p;
}
static void leave(void) {
    struct proc *wake[16];
    unsigned n = nwake, nfd = nclose;
    struct fd **fds = close_later;
    memcpy(wake, wake_later, n * sizeof *wake);
    nwake = 0;
    if (nfd) { close_later = NULL; nclose = close_room = 0; }
    unlock(&big);
    if (n) {
        for (unsigned i = 0; i < n; i++) poll_wakeup(wake[i]->fd, POLL_READ);
        lock(&big);
        for (unsigned i = 0; i < n; i++) if (!--wake[i]->waking) notify(&wake[i]->idle);
        unlock(&big);
    }
    if (nfd) {
        for (unsigned i = 0; i < nfd; i++) fd_close(fds[i]);
        free(fds);
    }
}

// ---- small things ------------------------------------------------------------

struct entry { struct entry *next; uint64_t key; void *value; };
static unsigned slot_of(const struct table *t, uint64_t key) { return (unsigned) ((key * 0x9e3779b97f4a7c15ull) >> 40) & (t->size - 1); }
static void *table_get(const struct table *t, uint64_t key) {
    if (!t->size) return NULL;
    for (struct entry *e = t->slots[slot_of(t, key)]; e; e = e->next) if (e->key == key) return e->value;
    return NULL;
}
static void table_put(struct table *t, uint64_t key, void *value) {
    if (t->count >= t->size) {
        struct table n = {.size = t->size ? t->size * 2 : 64};
        if (!(n.slots = calloc(n.size, sizeof *n.slots))) abort();
        for (unsigned i = 0; i < t->size; i++)
            for (struct entry *e = t->slots[i], *next; e; e = next) {
                next = e->next;
                unsigned s = slot_of(&n, e->key);
                e->next = n.slots[s]; n.slots[s] = e;
            }
        n.count = t->count;
        free(t->slots);
        *t = n;
    }
    struct entry *e = malloc(sizeof *e);
    if (!e) abort();
    unsigned s = slot_of(t, key);
    *e = (struct entry) {t->slots[s], key, value};
    t->slots[s] = e;
    t->count++;
}
static void table_remove(struct table *t, uint64_t key) {
    if (!t->size) return;
    for (struct entry **e = &t->slots[slot_of(t, key)]; *e; e = &(*e)->next)
        if ((*e)->key == key) {
            struct entry *gone = *e;
            *e = gone->next;
            free(gone);
            t->count--;
            return;
        }
}
static void table_free(struct table *t) {
    for (unsigned i = 0; i < t->size; i++)
        for (struct entry *e = t->slots[i], *next; e; e = next) { next = e->next; free(e); }
    free(t->slots);
    *t = (struct table) {0};
}

static void unqueue(struct work *w) { list_remove_safe(&w->link); list_init(&w->link); }
static bool queued(struct work *w) { return !list_empty(&w->link); }

// ---- waking --------------------------------------------------------------------

static bool available(struct thread *t) { return !t->stack && list_empty(&t->todo); }

static void wake_up(struct thread *t) {
    notify(&t->wake);
    if (t->rests) task_rest_call(t->rests);
}
static void wake_thread(struct thread *t) {
    wake_up(t);
    if (t->looper & POLLS) poll_wake_later(t->proc);
}
static struct thread *take_waiting(struct proc *p) {
    if (list_empty(&p->waiting)) return NULL;
    struct thread *t = list_first_entry(&p->waiting, struct thread, waiting);
    list_remove(&t->waiting); list_init(&t->waiting);
    return t;
}
static void wake_proc(struct proc *p) {
    struct thread *t = take_waiting(p);
    if (t) { wake_up(t); return; }
    list_for_each_entry(&p->threads, t, link)
        if ((t->looper & POLLS) && available(t)) { poll_wake_later(p); break; }
}
static void give_thread(struct thread *t, struct work *w) {
    list_add_tail(&t->todo, &w->link);
    t->ready = true;
}
// Not worth a return to user space by itself.
static void give_thread_later(struct thread *t, struct work *w) { list_add_tail(&t->todo, &w->link); }
static void give_proc(struct proc *p, struct work *w) {
    list_add_tail(&p->todo, &w->link);
    wake_proc(p);
}

// ---- references --------------------------------------------------------------

static void drop_node(struct node *n) {
    unqueue(&n->work);
    if (n->proc) table_remove(&n->proc->nodes, n->ptr);
    free(n);
}
// After a count went down: tell the owner, or forget the node.
static void settle_node(struct node *n, bool strong) {
    if (strong && (n->local_strong || n->internal_strong)) return;
    if (!strong && (n->local_weak || !list_empty(&n->refs))) return;
    if (n->proc && (n->has_strong || n->has_weak)) {
        if (!queued(&n->work)) give_proc(n->proc, &n->work);
    } else if (list_empty(&n->refs) && !n->local_strong && !n->local_weak && !n->internal_strong) drop_node(n);
}
// The first reference is only good if the owner learns of it, by the thread
// that is sending the object.
static bool node_inc(struct node *n, bool strong, bool internal, struct thread *teller) {
    if (strong) {
        if (internal) {
            if (!teller && !n->internal_strong && !(n->has_strong && n->proc && n == n->proc->context->manager)) return false;
            n->internal_strong++;
        } else n->local_strong++;
        if (!n->has_strong && teller) { unqueue(&n->work); give_thread_later(teller, &n->work); }
    } else {
        if (!internal) n->local_weak++;
        if (!n->has_weak && !queued(&n->work)) {
            if (!teller) return false;
            give_thread_later(teller, &n->work);
        }
    }
    return true;
}
static void node_dec(struct node *n, bool strong, bool internal) {
    if (strong) { if (internal) n->internal_strong--; else n->local_strong--; }
    else if (!internal) n->local_weak--;
    settle_node(n, strong);
}
static struct node *new_node(struct proc *p, uint64_t ptr, uint64_t cookie, uint32_t flags) {
    struct node *n = calloc(1, sizeof *n);
    if (!n) return NULL;
    list_init(&n->work.link); list_init(&n->async); list_init(&n->refs);
    n->work.type = W_NODE;
    n->proc = p; n->ptr = ptr; n->cookie = cookie;
    n->accepts_fds = flags & ACCEPTS_FDS; n->wants_secctx = flags & WANTS_SECCTX;
    table_put(&p->nodes, ptr, n);
    return n;
}

static struct ref *find_ref(struct proc *p, uint32_t handle, bool strong) {
    struct ref *r = handle < p->nrefs ? p->refs[handle] : NULL;
    return r && (!strong || r->strong) ? r : NULL;
}
static struct ref *ref_to(struct proc *p, struct node *n) {
    struct ref *r = table_get(&p->refs_by_node, (uintptr_t) n);
    if (r) return r;
    uint32_t h = n == p->context->manager ? 0 : 1;
    while (h < p->nrefs && p->refs[h]) h++;
    if (h >= p->nrefs) {
        unsigned size = p->nrefs ? p->nrefs * 2 : 32;
        struct ref **refs = realloc(p->refs, size * sizeof *refs);
        if (!refs) return NULL;
        memset(refs + p->nrefs, 0, (size - p->nrefs) * sizeof *refs);
        p->refs = refs; p->nrefs = size;
    }
    if (!(r = calloc(1, sizeof *r))) return NULL;
    r->proc = p; r->node = n; r->handle = h;
    p->refs[h] = r;
    table_put(&p->refs_by_node, (uintptr_t) n, r);
    list_add_tail(&n->refs, &r->link);
    return r;
}
static void drop_ref(struct ref *r) {
    struct proc *p = r->proc;
    struct node *n = r->node;
    p->refs[r->handle] = NULL;
    table_remove(&p->refs_by_node, (uintptr_t) n);
    if (r->strong) node_dec(n, true, true);   // the node stays: this ref is still in its list
    list_remove(&r->link);
    node_dec(n, false, true);
    if (r->death) { unqueue(&r->death->work); free(r->death); }
    free(r);
}
static bool ref_inc(struct ref *r, bool strong, struct thread *teller) {
    int *count = strong ? &r->strong : &r->weak;
    if (!*count && !node_inc(r->node, strong, true, teller)) return false;
    ++*count;
    return true;
}
static void ref_dec(struct ref *r, bool strong) {
    int *count = strong ? &r->strong : &r->weak;
    if (!*count) return;
    if (!--*count && strong) node_dec(r->node, true, true);
    if (!r->strong && !r->weak) drop_ref(r);
}

// ---- buffers -------------------------------------------------------------------

static struct buffer *take_buffer(struct proc *p, uint64_t size, bool async) {
    size = size ? ALIGN8(size) : 8;
    if (!p->view || (async && p->async_room < size)) return NULL;
    struct buffer *b, *best = NULL;
    list_for_each_entry(&p->buffers, b, link)
        if (b->free && b->size >= size && (!best || b->size < best->size)) { best = b; if (b->size == size) break; }
    if (!best) return NULL;
    if (best->size > size) {
        struct buffer *rest = calloc(1, sizeof *rest);
        if (!rest) return NULL;
        rest->at = best->at + size; rest->size = best->size - size; rest->free = true;
        list_add_after(&best->link, &rest->link);
        best->size = size;
    }
    best->free = false; best->async = async;
    best->user_may_free = best->delivered = false;
    best->txn = NULL; best->target = NULL;
    if (async) p->async_room -= size;
    return best;
}
static void merge_next(struct proc *p, struct buffer *b) {
    if (b->link.next == &p->buffers) return;
    struct buffer *next = list_entry(b->link.next, struct buffer, link);
    if (!next->free) return;
    b->size += next->size;
    list_remove(&next->link);
    free(next);
}
static void return_buffer(struct proc *p, struct buffer *b) {
    if (b->async) p->async_room += b->size;
    b->free = true;
    if (b->size >= 256 << 10) {            // big messages are rare: do not keep their memory
        uint64_t a = (b->at + 0x3fff) & ~0x3fffull, e = (b->at + b->size) & ~0x3fffull;
        if (e > a) madvise(p->view + a, e - a, MADV_FREE);
    }
    merge_next(p, b);
    if (b->link.prev != &p->buffers) {
        struct buffer *prev = list_entry(b->link.prev, struct buffer, link);
        if (prev->free) merge_next(p, prev);
    }
}
static struct buffer *find_buffer(struct proc *p, uint64_t addr) {
    struct buffer *b;
    list_for_each_entry(&p->buffers, b, link)
        if (p->base + b->at == addr) return b->free ? NULL : b;
    return NULL;
}

// ---- objects in messages -----------------------------------------------------------

static size_t object_size(uint32_t type) {
    switch ((int) type) {
        case T_BINDER: case T_WEAK_BINDER: case T_HANDLE: case T_WEAK_HANDLE: return sizeof(struct flat_object);
        case T_FD: return sizeof(struct fd_object);
        case T_PTR: return sizeof(struct ptr_object);
        case T_FDA: return sizeof(struct fda_object);
    }
    return 0;
}
// Let go of what the objects of a message in b refer to, the first count of them.
static void release_objects(struct proc *p, struct buffer *b, uint64_t count) {
    const uint64_t *offsets = (void *) (p->view + b->at + ALIGN8(b->data_size));
    for (uint64_t i = 0; i < count; i++) {
        uint64_t at = offsets[i];
        struct flat_object *o = (void *) (p->view + b->at + at);
        if (at + sizeof *o > b->data_size) continue;
        switch ((int) o->type) {
            case T_BINDER: case T_WEAK_BINDER: {
                struct node *n = table_get(&p->nodes, o->binder);
                if (n) node_dec(n, (int) o->type == T_BINDER, false);
                break;
            }
            case T_HANDLE: case T_WEAK_HANDLE: {
                struct ref *r = find_ref(p, o->handle, false);
                if (r) ref_dec(r, (int) o->type == T_HANDLE);
                break;
            }
        }
    }
}
static void release_buffer(struct proc *p, struct buffer *b) {
    struct node *target = b->target;
    if (b->txn) { b->txn->buffer = NULL; b->txn = NULL; }
    if (target && b->async) {              // the next one-way call to it
        if (list_empty(&target->async)) target->busy = false;
        else {
            struct work *w = list_first_entry(&target->async, struct work, link);
            unqueue(w);
            give_proc(p, w);
        }
    }
    b->target = NULL;
    if (target) node_dec(target, true, false);
    release_objects(p, b, b->offsets_size / 8);
    return_buffer(p, b);
}

// ---- transactions ----------------------------------------------------------------------

static void free_txn(struct txn *t) {
    if (t->buffer) t->buffer->txn = NULL;
    for (unsigned i = 0; i < t->nfixups; i++) if (t->fixups[i].fd) close_fd_later(t->fixups[i].fd);
    free(t->fixups);
    free(t);
}
static void pop_txn(struct thread *thread, struct txn *t) {
    if (thread && thread->stack == t) thread->stack = t->from_parent;
    t->from = NULL;
}
// Nobody will answer t: tell the caller, or its caller if it is gone.
static void fail_reply(struct txn *t, uint32_t cmd) {
    while (t) {
        struct thread *from = t->from;
        struct txn *next = t->from_parent;
        if (from) {
            pop_txn(from, t);
            free_txn(t);
            if (!queued(&from->reply_failed.work)) {
                from->reply_failed.cmd = cmd;
                give_thread(from, &from->reply_failed.work);
                wake_thread(from);
            }
            return;
        }
        free_txn(t);
        t = next;
    }
}
// w never reaches anyone.
static void discard(struct proc *p, struct work *w) {
    unqueue(w);
    switch (w->type) {
        case W_TXN: {
            struct txn *t = container_of(w, struct txn, work);
            struct buffer *b = t->buffer;
            if (b) release_buffer(p, b);
            if (t->from && !(t->flags & TF_ONE_WAY) && t->to_proc) fail_reply(t, BR_DEAD_REPLY);
            else free_txn(t);
            break;
        }
        case W_COMPLETE: free(w); break;
        case W_CLEAR: case W_DEAD_AND_CLEAR: free(container_of(w, struct death, work)); break;
        case W_DEAD: case W_NODE: case W_ERROR: break;   // owned by others
    }
}

static void deliver(struct txn *t, struct proc *p, struct thread *thread) {
    struct node *n = t->buffer->target;
    if ((t->flags & TF_ONE_WAY) && n) {
        if (n->busy) { list_add_tail(&n->async, &t->work.link); return; }
        n->busy = true;
    }
    if (!thread) thread = take_waiting(p);
    if (thread) { give_thread(thread, &t->work); wake_thread(thread); }
    else give_proc(p, &t->work);
}

struct incoming {                          // a message as it was read from the sender
    struct txn_data tr;
    char *data;                            // data, offsets, extra buffers
    uint64_t total, extra;                 // everything; where the extra buffers start
    unsigned nfds;
    struct fixup *fds;
    uint64_t *extra_at;                    // per object, for T_PTR
};

// Read a message, without the lock. False: tell the sender it failed.
static bool take_in(struct incoming *in, uint64_t buffers_size) {
    const struct txn_data *tr = &in->tr;
    if (tr->data_size > MAX_BUFFER || tr->offsets_size > MAX_BUFFER || buffers_size > MAX_BUFFER || tr->offsets_size % 8 || buffers_size % 8) return false;
    uint64_t offsets_at = ALIGN8(tr->data_size), count = tr->offsets_size / 8;
    in->extra = offsets_at + tr->offsets_size;
    in->total = in->extra + buffers_size;
    if (!(in->data = malloc(in->total + 8))) return false;
    if (tr->data_size && user_read(tr->buffer, in->data, tr->data_size)) return false;
    memset(in->data + tr->data_size, 0, offsets_at - tr->data_size);
    if (count && user_read(tr->offsets, in->data + offsets_at, tr->offsets_size)) return false;
    const uint64_t *offsets = (void *) (in->data + offsets_at);
    uint64_t least = 0, extra = in->extra;
    if (buffers_size && !(in->extra_at = calloc(count + 1, 8))) return false;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t at = offsets[i];
        if (at % 4 || at < least || at > tr->data_size || tr->data_size - at < 4) return false;
        size_t size = object_size(*(uint32_t *) (in->data + at));
        if (!size || tr->data_size - at < size) return false;
        least = at + size;
        uint64_t first = 0, nfds = 0;      // descriptors: where the numbers are
        switch (*(int *) (in->data + at)) {
            case T_FD: first = at + offsetof(struct fd_object, fd); nfds = 1; break;
            case T_PTR: {
                struct ptr_object *o = (void *) (in->data + at);
                if (!in->extra_at || o->length > in->total - extra) return false;
                if (o->length && user_read(o->buffer, in->data + extra, o->length)) return false;
                if (o->flags & PTR_HAS_PARENT) {
                    if (o->parent >= i) return false;
                    struct ptr_object *parent = (void *) (in->data + offsets[o->parent]);
                    if ((int) parent->type != T_PTR || parent->length < 8 || o->parent_offset > parent->length - 8) return false;
                }
                in->extra_at[i] = extra;
                extra += ALIGN8(o->length);
                if (extra > in->total) return false;
                break;
            }
            case T_FDA: {
                struct fda_object *o = (void *) (in->data + at);
                if (!in->extra_at || o->parent >= i) return false;
                struct ptr_object *parent = (void *) (in->data + offsets[o->parent]);
                if ((int) parent->type != T_PTR || o->count > parent->length / 4 || o->parent_offset % 4 || o->parent_offset > parent->length - o->count * 4) return false;
                first = in->extra_at[o->parent] + o->parent_offset; nfds = o->count;
                break;
            }
        }
        if (!nfds) continue;
        struct fixup *f = realloc(in->fds, (in->nfds + nfds) * sizeof *f);
        if (!f) return false;
        in->fds = f;
        for (uint64_t k = 0; k < nfds; k++) {
            struct fd *fd = f_get_retain(*(int32_t *) (in->data + first + 4 * k));
            if (!fd) return false;
            f[in->nfds++] = (struct fixup) {(uint32_t) (first + 4 * k), fd};
        }
    }
    return true;
}

// Rewrite the objects of a message that was copied to b, from p's to to's.
static bool translate(struct proc *p, struct thread *thread, struct proc *to, struct buffer *b, const struct incoming *in, uint64_t *done) {
    char *data = to->view + b->at;
    const uint64_t *offsets = (void *) (data + ALIGN8(b->data_size));
    for (uint64_t i = 0; i < b->offsets_size / 8; i++, ++*done) {
        struct flat_object *o = (void *) (data + offsets[i]);
        switch ((int) o->type) {
            case T_BINDER: case T_WEAK_BINDER: {
                bool strong = (int) o->type == T_BINDER;
                struct node *n = table_get(&p->nodes, o->binder);
                if (!n && !(n = new_node(p, o->binder, o->cookie, o->flags))) return false;
                if (n->cookie != o->cookie) return false;
                struct ref *r = ref_to(to, n);
                if (!r || !ref_inc(r, strong, thread)) return false;
                o->type = strong ? T_HANDLE : T_WEAK_HANDLE;
                o->binder = 0; o->handle = r->handle; o->cookie = 0;
                break;
            }
            case T_HANDLE: case T_WEAK_HANDLE: {
                bool strong = (int) o->type == T_HANDLE;
                struct ref *r = find_ref(p, o->handle, strong);
                if (!r) return false;
                struct node *n = r->node;
                if (n->proc == to) {
                    node_inc(n, strong, false, NULL);
                    o->type = strong ? T_BINDER : T_WEAK_BINDER;
                    o->binder = n->ptr; o->cookie = n->cookie;
                } else {
                    struct ref *theirs = ref_to(to, n);
                    if (!theirs || !ref_inc(theirs, strong, NULL)) {
                        // The sender's reference does as well as the owner's word.
                        if (!theirs) return false;
                        if (strong) { n->internal_strong++; theirs->strong++; } else theirs->weak++;
                    }
                    o->binder = 0; o->handle = theirs->handle; o->cookie = 0;
                }
                break;
            }
            case T_PTR: {
                struct ptr_object *q = (void *) o;
                q->buffer = to->base + b->at + in->extra_at[i];
                if (q->flags & PTR_HAS_PARENT) memcpy(data + in->extra_at[q->parent] + q->parent_offset, &q->buffer, 8);
                break;
            }
        }
    }
    return true;
}

static void set_error(struct thread *thread, uint32_t cmd, uint32_t command, int param) {
    static uint32_t id;
    thread->error = (struct extended_error) {++id, command, param};
    if (queued(&thread->failed.work)) return;
    thread->failed.cmd = cmd;
    give_thread(thread, &thread->failed.work);
}

static void transact(struct proc *p, struct thread *thread, const struct txn_data *tr, uint64_t buffers_size, bool reply) {
    struct incoming in = {.tr = *tr};
    bool ok = take_in(&in, buffers_size);
    const bool oneway = !reply && (tr->flags & TF_ONE_WAY);
    const char *label = selinux_task_label(current->pid);
    lock(&big);
    uint32_t error = BR_FAILED_REPLY;
    const char *why = "bad message";
    struct txn *answered = NULL, *t = NULL;
    struct node *node = NULL;
    struct proc *to = NULL;
    struct thread *to_thread = NULL;
    if (reply) {
        answered = thread->stack;
        if (!answered || answered->to != thread) { answered = NULL; why = "nothing to reply to"; goto failed; }
        thread->stack = answered->to_parent;
        answered->to = NULL;
        to_thread = answered->from;
        if (!ok) goto failed;
        if (!to_thread) { error = BR_DEAD_REPLY; why = "caller is gone"; goto failed; }
        if (to_thread->stack != answered) { answered = NULL; why = "caller waits for another reply"; goto failed; }
        to = to_thread->proc;
        if (in.nfds && !(answered->flags & TF_ACCEPT_FDS)) { why = "caller takes no descriptors"; goto failed; }
    } else {
        if (!ok) goto failed;
        if (tr->target.handle) {
            struct ref *r = find_ref(p, tr->target.handle, true);
            if (!r) { why = "no such handle"; goto failed; }
            node = r->node;
        } else node = p->context->manager;
        if (!node || !node->proc) { error = BR_DEAD_REPLY; why = "target is dead"; goto failed; }
        to = node->proc;
        if (!tr->target.handle && to == p) { why = "calling itself"; goto failed; }
        if (in.nfds && !node->accepts_fds) { why = "target takes no descriptors"; goto failed; }
        if (to->frozen && !oneway) { to->frozen_sync = true; error = BR_FROZEN_REPLY; why = "target is frozen"; goto failed; }
        if (!oneway && thread->stack) {
            if (thread->stack->to != thread) { why = "bad stack"; goto failed; }
            // A thread of the target that waits for us, maybe by way of others, takes it.
            for (struct txn *up = thread->stack; up; up = up->from_parent)
                if (up->from && up->from->proc == to) { to_thread = up->from; break; }
        }
    }
    const size_t label_size = node && node->wants_secctx ? strlen(label) + 1 : 0;
    t = calloc(1, sizeof *t);
    struct work *complete = calloc(1, sizeof *complete);
    struct buffer *b = t && complete ? take_buffer(to, in.total + ALIGN8(label_size), oneway) : NULL;
    if (!b) { free(complete); free(t); t = NULL; why = "no room in the target's buffer"; goto failed; }
    char *data = to->view + b->at;
    memcpy(data, in.data, in.total);
    b->data_size = tr->data_size; b->offsets_size = tr->offsets_size;
    list_init(&t->work.link); list_init(&complete->link);
    t->work.type = W_TXN; complete->type = W_COMPLETE;
    if (label_size) {
        memcpy(data + in.total, label, label_size);
        t->secctx = to->base + b->at + in.total;
    }
    uint64_t done = 0;
    if (!translate(p, thread, to, b, &in, &done)) {
        release_objects(to, b, done);
        return_buffer(to, b);
        free(complete); free(t); t = NULL;
        why = "bad object";
        goto failed;
    }
    t->buffer = b; b->txn = t;
    b->target = node;
    if (node) node_inc(node, true, false, NULL);
    t->code = tr->code; t->flags = tr->flags; t->euid = current->euid;
    t->to_proc = to;
    t->fixups = in.fds; t->nfixups = in.nfds; in.fds = NULL; in.nfds = 0;
    if (trace) printk("BINDER %d:%d -> %d:%d %s code=%#x flags=%#x size=%llu+%llu\n", p->pid, thread->tid, to->pid, to_thread ? to_thread->tid : 0,
        reply ? "reply" : oneway ? "oneway" : "call", tr->code, tr->flags, (unsigned long long) tr->data_size, (unsigned long long) tr->offsets_size);
    if (reply) {
        give_thread(thread, complete);
        pop_txn(to_thread, answered);
        give_thread(to_thread, &t->work);
        wake_thread(to_thread);
        free_txn(answered);
    } else if (oneway) {
        give_thread(thread, complete);
        deliver(t, to, NULL);
    } else {
        give_thread_later(thread, complete);
        t->pid = p->pid;
        t->from = thread; t->from_parent = thread->stack;
        thread->stack = t;
        deliver(t, to, to_thread);
    }
    goto out;
failed:
    if (trace || !reply) printk("BINDER %d:%d (%.16s): %s to %d (handle %u, code %#x, %llu bytes) failed: %s\n", p->pid, thread->tid, current->comm, reply ? "reply" : "call",
        to ? to->pid : 0, tr->target.handle, tr->code, (unsigned long long) tr->data_size, why);
    if (reply && answered) {
        set_error(thread, BR_TRANSACTION_COMPLETE, 0, 0);
        fail_reply(answered, error);
    } else set_error(thread, error, error, error == BR_DEAD_REPLY ? _ESRCH : _EINVAL);
out:
    leave();
    for (unsigned i = 0; i < in.nfds; i++) fd_close(in.fds[i].fd);
    free(in.fds); free(in.data); free(in.extra_at);
}

// ---- threads and processes ---------------------------------------------------------------

static struct thread *thread_of(struct proc *p) {
    struct thread *t;
    list_for_each_entry(&p->threads, t, link) if (t->tid == current->pid) {
        if (p->threads.next != &t->link) { list_remove(&t->link); list_add(&p->threads, &t->link); }   // found sooner next time
        return t;
    }
    if (p->dead || !(t = calloc(1, sizeof *t))) return NULL;
    t->proc = p; t->tid = current->pid;
    list_init(&t->waiting); list_init(&t->todo);
    list_init(&t->failed.work.link); list_init(&t->reply_failed.work.link);
    t->failed.work.type = t->reply_failed.work.type = W_ERROR;
    cond_init(&t->wake);
    list_add(&p->threads, &t->link);
    return t;
}
static void free_thread(struct thread *t) { cond_destroy(&t->wake); free(t); }
static void drop_thread(struct thread *thread) {
    struct proc *p = thread->proc;
    struct txn *unanswered = thread->stack && thread->stack->to == thread ? thread->stack : NULL;
    list_remove(&thread->link);
    list_remove_safe(&thread->waiting); list_init(&thread->waiting);
    for (struct txn *t = thread->stack; t; ) {
        if (t->to == thread) {
            t->to = NULL; t->to_proc = NULL;
            if (t->buffer) { t->buffer->txn = NULL; t->buffer = NULL; }
            t = t->to_parent;
        } else if (t->from == thread) {
            t->from = NULL;
            t = t->from_parent;
        } else break;
    }
    thread->stack = NULL;
    if (unanswered) fail_reply(unanswered, BR_DEAD_REPLY);
    while (!list_empty(&thread->todo)) discard(p, list_first_entry(&thread->todo, struct work, link));
    thread->gone = true;
    wake_up(thread);
    if (!thread->users) free_thread(thread);
}

static void free_proc(struct proc *p) {
    struct buffer *b, *tmp;
    list_for_each_entry_safe(&p->buffers, b, tmp, link) free(b);
    if (p->view) munmap(p->view, p->size);
    table_free(&p->nodes); table_free(&p->refs_by_node);
    free(p->refs);
    cond_destroy(&p->idle);
    free(p);
}
static void release_proc(struct proc *p) { if (!--p->refcount) free_proc(p); }

static void end_proc(struct proc *p) {
    p->dead = true;
    list_remove(&p->link);
    while (!list_empty(&p->threads)) drop_thread(list_first_entry(&p->threads, struct thread, link));
    struct context *context = p->context;
    if (context->manager && context->manager->proc == p) context->manager = NULL;
    while (!list_empty(&p->todo)) discard(p, list_first_entry(&p->todo, struct work, link));
    while (!list_empty(&p->dead_seen)) discard(p, list_first_entry(&p->dead_seen, struct work, link));
    // Handles first, while everything they lead to is there.
    for (unsigned h = 0; h < p->nrefs; h++) if (p->refs[h]) drop_ref(p->refs[h]);
    for (unsigned i = 0; i < p->nodes.size; i++)
        for (struct entry *e = p->nodes.slots[i]; e; e = e->next) {
            struct node *n = e->value;
            unqueue(&n->work);
            while (!list_empty(&n->async)) {
                struct txn *t = list_first_entry(&n->async, struct txn, work.link);
                unqueue(&t->work);
                if (t->buffer) t->buffer->target = NULL;
                free_txn(t);
            }
            n->proc = NULL;
            n->has_strong = n->has_weak = false;
            if (list_empty(&n->refs)) { free(n); continue; }
            n->local_strong = n->local_weak = 0;
            struct ref *r;
            list_for_each_entry(&n->refs, r, link)
                if (r->death && !queued(&r->death->work)) {
                    r->death->work.type = W_DEAD;
                    give_proc(r->proc, &r->death->work);
                }
        }
    p->nodes.count = 0;
    struct buffer *b;
    list_for_each_entry(&p->buffers, b, link) if (b->txn) { b->txn->buffer = NULL; b->txn = NULL; }
}

// ---- commands ------------------------------------------------------------------------------

static void change_ref(struct proc *p, uint32_t handle, uint32_t cmd) {
    const bool strong = cmd == BC_ACQUIRE || cmd == BC_RELEASE, more = cmd == BC_ACQUIRE || cmd == BC_INCREFS;
    struct ref *r = find_ref(p, handle, false);
    if (!r && !handle && more && p->context->manager && p->context->manager->proc != p) r = ref_to(p, p->context->manager);
    if (!r) { if (trace) printk("BINDER %d: no handle %u to count\n", p->pid, handle); return; }
    if (!more) ref_dec(r, strong);
    else if (!ref_inc(r, strong, NULL) && trace) printk("BINDER %d: handle %u cannot be acquired\n", p->pid, handle);
}
static void counted(struct proc *p, const struct ptr_cookie *pc, bool strong) {
    struct node *n = table_get(&p->nodes, pc->ptr);
    if (!n || n->cookie != pc->cookie) return;
    bool *pending = strong ? &n->pending_strong : &n->pending_weak;
    if (!*pending) return;
    *pending = false;
    node_dec(n, strong, false);
}
static void to_me(struct thread *t, struct work *w) {
    if (t->looper & (REGISTERED | ENTERED)) give_thread(t, w); else give_proc(t->proc, w);
}
static void request_death(struct proc *p, const struct handle_cookie *hc) {
    struct ref *r = find_ref(p, hc->handle, false);
    if (!r || r->death) return;
    struct death *d = calloc(1, sizeof *d);
    if (!d) return;
    list_init(&d->work.link);
    d->cookie = hc->cookie;
    r->death = d;
    if (!r->node->proc) { d->work.type = W_DEAD; give_proc(p, &d->work); }
}
static void clear_death(struct thread *t, const struct handle_cookie *hc) {
    struct ref *r = find_ref(t->proc, hc->handle, false);
    if (!r || !r->death || r->death->cookie != hc->cookie) return;
    struct death *d = r->death;
    r->death = NULL;
    if (queued(&d->work)) d->work.type = W_DEAD_AND_CLEAR;
    else { d->work.type = W_CLEAR; to_me(t, &d->work); }
}
static void dead_done(struct thread *t, uint64_t cookie) {
    struct death *d, *tmp;
    list_for_each_entry_safe(&t->proc->dead_seen, d, tmp, work.link)
        if (d->cookie == cookie) {
            unqueue(&d->work);
            if (d->work.type == W_DEAD_AND_CLEAR) { d->work.type = W_CLEAR; to_me(t, &d->work); }
            return;
        }
}

static int write_commands(struct proc *p, struct thread *thread, struct write_read *bwr) {
    char small[1024], *buf = small;
    uint64_t size = bwr->write_size - bwr->write_consumed, at = 0;
    if (bwr->write_consumed > bwr->write_size || size > MAX_BUFFER) return _EINVAL;
    if (size > sizeof small && !(buf = malloc(size))) return _ENOMEM;
    int err = user_read(bwr->write_buffer + bwr->write_consumed, buf, size) ? _EFAULT : 0;
    while (!err && size - at >= 4 && !queued(&thread->failed.work)) {
        uint32_t cmd;
        memcpy(&cmd, buf + at, 4);
        const size_t n = cmd >> 16 & 0x3fff;
        union { uint32_t handle; uint64_t ptr; struct ptr_cookie pc; struct handle_cookie hc; struct txn_data_sg tr; char raw[128]; } a = {0};
        if (n > sizeof a || n > size - at - 4) { err = _EINVAL; break; }
        memcpy(&a, buf + at + 4, n);
        at += 4 + n;
        if (cmd == BC_TRANSACTION || cmd == BC_REPLY || cmd == BC_TRANSACTION_SG || cmd == BC_REPLY_SG) {
            transact(p, thread, &a.tr.t, a.tr.buffers_size, cmd == BC_REPLY || cmd == BC_REPLY_SG);
            bwr->write_consumed += 4 + n;
            continue;
        }
        lock(&big);
        switch (cmd) {
            case BC_INCREFS: case BC_ACQUIRE: case BC_RELEASE: case BC_DECREFS: change_ref(p, a.handle, cmd); break;
            case BC_INCREFS_DONE: counted(p, &a.pc, false); break;
            case BC_ACQUIRE_DONE: counted(p, &a.pc, true); break;
            case BC_FREE_BUFFER: {
                struct buffer *b = find_buffer(p, a.ptr);
                if (b && b->user_may_free) release_buffer(p, b);
                break;
            }
            case BC_REGISTER_LOOPER:
                if ((thread->looper & ENTERED) || !p->requested) thread->looper |= INVALID;
                else { p->requested--; p->started++; }
                thread->looper |= REGISTERED;
                break;
            case BC_ENTER_LOOPER: thread->looper |= ENTERED; break;
            case BC_EXIT_LOOPER: thread->looper |= EXITED; break;
            case BC_REQUEST_DEATH_NOTIFICATION: request_death(p, &a.hc); break;
            case BC_CLEAR_DEATH_NOTIFICATION: clear_death(thread, &a.hc); break;
            case BC_DEAD_BINDER_DONE: dead_done(thread, a.ptr); break;
            default: printk("BINDER %d: unknown command %#x\n", p->pid, cmd); err = _EINVAL;
        }
        leave();
        if (!err) bwr->write_consumed += 4 + n;
    }
    if (buf != small) free(buf);
    return err;
}

struct out { char *p; size_t n, cap; };
static void say(struct out *o, uint32_t cmd, const void *arg, size_t n) {
    memcpy(o->p + o->n, &cmd, 4);
    if (n) memcpy(o->p + o->n + 4, arg, n);
    o->n += 4 + n;
}
static void read_node(struct proc *p, struct node *n, struct out *o) {
    const bool strong = n->internal_strong || n->local_strong, weak = strong || !list_empty(&n->refs) || n->local_weak;
    const struct ptr_cookie pc = {n->ptr, n->cookie};
    if (weak && !n->has_weak) { n->has_weak = n->pending_weak = true; n->local_weak++; say(o, BR_INCREFS, &pc, sizeof pc); }
    if (strong && !n->has_strong) { n->has_strong = n->pending_strong = true; n->local_strong++; say(o, BR_ACQUIRE, &pc, sizeof pc); }
    if (!strong && n->has_strong) { n->has_strong = false; say(o, BR_RELEASE, &pc, sizeof pc); }
    if (!weak && n->has_weak) { n->has_weak = false; say(o, BR_DECREFS, &pc, sizeof pc); }
    if (!weak && !strong) drop_node(n);
    (void) p;
}

// Binder can be opened in the zygote, before the app has its UID.
// Size the pool when dispatching, after specialization. Additional loopers
// stay around for the process lifetime, even after a short boot burst.
static unsigned looper_limit(const struct proc *p) {
    if (current->uid < 10000) return p->max_threads;
    if (task_thread_limit <= IOS_GUEST_THREADS && p->max_threads > 2) return 2;
    if (p->max_threads > 4 && platform_guest_memory_choice() < (4ull << 30)) return 4;
    return p->max_threads;
}

// The thread makes its read again, or leaves for a signal.
void binder_rest_end(void *rested, bool leaves) {
    struct thread *t = rested;
    lock(&big);
    t->rests = 0;
    t->users--;
    if (t->gone) {
        if (!t->users) free_thread(t);
    } else {
        list_remove_safe(&t->waiting); list_init(&t->waiting);
        if (leaves && !list_empty(&t->proc->todo)) wake_proc(t->proc);
    }
    leave();
}

static int read_commands(struct proc *p, struct thread *thread, struct write_read *bwr, bool nonblock) {
    char buf[1024];
    if (bwr->read_consumed > bwr->read_size) return _EINVAL;
    struct out o = {buf, 0, bwr->read_size - bwr->read_consumed};
    if (o.cap > sizeof buf) o.cap = sizeof buf;
    if (!bwr->read_consumed) say(&o, BR_NOOP, NULL, 0);
    const size_t head = o.n;
    int err = 0;
    struct txn *t = NULL;
    struct fixup *fixups = NULL;
    unsigned nfixups = 0;
    char *message = NULL;
    unsigned idle = 0;                     // ms
    lock(&big);
again:;
    const bool for_proc = available(thread);
    while (!(thread->ready || thread->must_return || (for_proc && !list_empty(&p->todo)))) {
        if (nonblock) { err = _EAGAIN; break; }
        if (for_proc && list_empty(&thread->waiting)) list_add(&p->waiting, &thread->waiting);
        thread->users++;
        if (nwake || nclose) { leave(); lock(&big); }
        if (!thread->gone && !(thread->ready || thread->must_return || (for_proc && !list_empty(&p->todo)))) {
            const unsigned rest = for_proc && (thread->looper & (REGISTERED | ENTERED)) ? task_rest_ms() : 0;
            if (rest && idle >= rest && task_may_rest()) {
                // Those with a host thread go first. It stays counted in users.
                task_rest_prepare();
                list_remove_safe(&thread->waiting);
                list_add_tail(&p->waiting, &thread->waiting);
                thread->rests = current->pid;
                current->rest_binder = thread;
                current->rest_fd = fd_retain(p->fd);
                current->rest_until = 0;
                leave();
                return _EINTR;             // see task_rest
            }
            struct timespec some = {.tv_sec = rest / 1000};
            current->blocking = true;
            err = wait_for(&thread->wake, &big, rest ? &some : NULL);
            current->blocking = false;
            if (err == _ETIMEDOUT) { err = 0; idle += rest; }
        }
        thread->users--;
        if (thread->gone) {                // the process is over
            if (!thread->users) free_thread(thread);
            leave();
            return _EINTR;
        }
        if (err || thread->ready || thread->must_return || (for_proc && !list_empty(&p->todo))) { list_remove_safe(&thread->waiting); list_init(&thread->waiting); }
        if (err) break;
    }
    const bool returns = thread->must_return;
    thread->must_return = false;
    if (err) {
        // Woken for work that another thread can do, and leaving.
        if (!list_empty(&p->todo)) wake_proc(p);
        leave();
        return err;
    }
    while (!t) {
        struct list *list = !list_empty(&thread->todo) ? &thread->todo : for_proc && !list_empty(&p->todo) ? &p->todo : NULL;
        if (!list) {
            if (o.n == head && !returns) goto again;
            break;
        }
        if (o.cap - o.n < sizeof(struct txn_data_secctx) + 4) break;
        struct work *w = list_first_entry(list, struct work, link);
        unqueue(w);
        if (list_empty(&thread->todo)) thread->ready = false;
        switch (w->type) {
            case W_TXN: t = container_of(w, struct txn, work); break;
            case W_ERROR: {
                uint32_t cmd = w == &thread->failed.work ? thread->failed.cmd : thread->reply_failed.cmd;
                say(&o, cmd, NULL, 0);
                break;
            }
            case W_COMPLETE: say(&o, BR_TRANSACTION_COMPLETE, NULL, 0); free(w); break;
            case W_NODE: read_node(p, container_of(w, struct node, work), &o); break;
            case W_CLEAR: {
                struct death *d = container_of(w, struct death, work);
                say(&o, BR_CLEAR_DEATH_NOTIFICATION_DONE, &d->cookie, 8);
                free(d);
                break;
            }
            case W_DEAD: case W_DEAD_AND_CLEAR: {
                struct death *d = container_of(w, struct death, work);
                say(&o, BR_DEAD_BINDER, &d->cookie, 8);
                list_add_tail(&p->dead_seen, &w->link);
                goto done;                 // its handler may make calls
            }
        }
    }
    if (t) {
        struct buffer *b = t->buffer;
        struct node *n = b->target;
        const uint64_t at = p->base + b->at;
        struct txn_data_secctx tr = {.t = {.code = t->code, .flags = t->flags, .sender_pid = t->pid, .sender_euid = t->euid,
            .data_size = b->data_size, .offsets_size = b->offsets_size, .buffer = at, .offsets = at + ALIGN8(b->data_size)}, .secctx = t->secctx};
        if (n) { tr.t.target.ptr = n->ptr; tr.t.cookie = n->cookie; }
        if (t->secctx) say(&o, BR_TRANSACTION_SEC_CTX, &tr, sizeof tr);
        else say(&o, n ? BR_TRANSACTION : BR_REPLY, &tr.t, sizeof tr.t);
        fixups = t->fixups; nfixups = t->nfixups;
        t->fixups = NULL; t->nfixups = 0;
        message = p->view + b->at;
        b->user_may_free = b->delivered = true;
        if (n && !(t->flags & TF_ONE_WAY)) {
            t->to = thread; t->to_parent = thread->stack;
            thread->stack = t;
        } else free_txn(t);
    }
done:
    if (!p->requested && list_empty(&p->waiting) && (thread->looper & (REGISTERED | ENTERED)) && head && p->started < looper_limit(p)) {
        p->requested++;
        const uint32_t cmd = BR_SPAWN_LOOPER;
        memcpy(buf, &cmd, 4);
    }
    leave();
    for (unsigned i = 0; i < nfixups; i++) {
        int32_t f = f_install(fixups[i].fd, O_CLOEXEC_);
        if (f < 0) printk("BINDER %d: a descriptor was lost (%d)\n", p->pid, f);
        memcpy(message + fixups[i].at, &f, 4);
    }
    free(fixups);
    if (user_write(bwr->read_buffer + bwr->read_consumed, buf, o.n)) return _EFAULT;
    bwr->read_consumed += o.n;
    return 0;
}

// ---- the device -----------------------------------------------------------------------------

static int binder_open(int UNUSED(major), int minor, struct fd *fd) {
    if ((unsigned) minor >= sizeof contexts / sizeof *contexts) return _ENXIO;
    struct proc *p = calloc(1, sizeof *p);
    if (!p) return _ENOMEM;
    trace = getenv("LX_BINDER") != NULL;
    p->context = &contexts[minor];
    p->pid = current->tgid;
    p->fd = fd;
    p->refcount = 1;
    p->max_threads = 0;
    list_init(&p->threads); list_init(&p->waiting); list_init(&p->todo); list_init(&p->dead_seen); list_init(&p->buffers);
    cond_init(&p->idle);
    lock(&big);
    list_add(&procs, &p->link);
    unlock(&big);
    fd->data = p;
    return 0;
}
// Threads that wait in a read hold on to the descriptor; IPCThreadState::stopProcess()
// closes it to make them return, find it gone, and end.
static void binder_flush(struct fd *fd) {
    struct proc *p = fd->data;
    if (!p) return;
    lock(&big);
    struct thread *t;
    list_for_each_entry(&p->threads, t, link) { t->must_return = true; wake_up(t); }
    unlock(&big);
}

static int binder_close(struct fd *fd) {
    struct proc *p = fd->data;
    if (!p) return 0;
    lock(&big);
    end_proc(p);
    while (p->waking) wait_for_ignore_signals(&p->idle, &big, NULL);
    p->fd = NULL;
    release_proc(p);
    leave();
    return 0;
}

static int binder_mmap(struct fd *fd, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int UNUSED(flags)) {
    struct proc *p = fd->data;
    uint64_t size = (uint64_t) pages << PAGE_BITS;
    if (offset || (prot & P_WRITE) || p->pid != current->tgid) return _EPERM;
    if (size > MAX_BUFFER) size = MAX_BUFFER;
    size &= ~0x3fffull;
    if (!size) return _EINVAL;
    void *view = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (view == MAP_FAILED) return _ENOMEM;
    vm_address_t theirs = 0;
    vm_prot_t cur, max;
    struct buffer *b = calloc(1, sizeof *b);
    if (!b || vm_remap(mach_task_self(), &theirs, size, 0, VM_FLAGS_ANYWHERE, mach_task_self(), (uintptr_t) view, FALSE, &cur, &max, VM_INHERIT_NONE) != KERN_SUCCESS) {
        free(b);
        munmap(view, size);
        return _ENOMEM;
    }
    lock(&big);
    if (p->view) { unlock(&big); free(b); munmap(view, size); munmap((void *) theirs, size); return _EBUSY; }
    b->size = size; b->free = true;
    list_add(&p->buffers, &b->link);
    p->view = view; p->size = size; p->base = (uint64_t) start << PAGE_BITS;
    p->async_room = size / 2;
    unlock(&big);
    return pt_map(mem, start, size >> PAGE_BITS, (void *) theirs, 0, prot);
}

static int binder_poll(struct fd *fd) {
    struct proc *p = fd->data;
    if (p->pid != current->tgid) return 0;
    lock(&big);
    struct thread *t = thread_of(p);
    bool ready = false;
    if (t) {
        t->looper |= POLLS;
        ready = t->ready || (available(t) && !list_empty(&p->todo));
    }
    unlock(&big);
    return ready ? POLL_READ : 0;
}

static int become_manager(struct proc *p, const struct flat_object *o) {
    struct context *c = p->context;
    if (c->manager) return _EBUSY;
    if (c->claimed && c->uid != current->euid) return _EPERM;
    struct node *n = new_node(p, o->binder, o->cookie, o->flags);
    if (!n) return _ENOMEM;
    n->local_weak++; n->local_strong++;
    n->has_strong = n->has_weak = true;
    c->manager = n; c->uid = current->euid; c->claimed = true;
    return 0;
}

static ssize_t binder_ioctl_size(int UNUSED(cmd)) { return 0; }
static int binder_ioctl(struct fd *fd, int command, void *arg) {
    struct proc *p = fd->data;
    const uint32_t cmd = command;
    const addr_t at = (uintptr_t) arg;
    if (p->pid != current->tgid) return _EINVAL;   // inherited: open your own
    union { struct write_read bwr; uint32_t n; struct flat_object o; struct node_debug_info node; struct node_info_for_ref ref;
        struct freeze_info freeze; struct frozen_info frozen; struct extended_error error; } a = {0};
    const size_t size = cmd >> 16 & 0x3fff;
    if (size > sizeof a) return _EINVAL;
    if ((cmd >> 30 & 1) && size && at && user_read(at, &a, size)) return _EFAULT;
    int err = 0;
    lock(&big);
    struct thread *thread = thread_of(p);
    if (!thread) { unlock(&big); return _ENOMEM; }
    p->refcount++;
    bool answer = cmd >> 31;
    switch (cmd) {
        case B_WRITE_READ:
            unlock(&big);
            if (a.bwr.write_size) err = write_commands(p, thread, &a.bwr);
            if (err) a.bwr.read_consumed = 0;
            else if (a.bwr.read_size) err = read_commands(p, thread, &a.bwr, fd_getflags(fd) & O_NONBLOCK_);
            if (user_write(at, &a.bwr, sizeof a.bwr)) err = _EFAULT;
            answer = false;
            lock(&big);
            break;
        case B_VERSION: a.n = 8; break;
        case B_SET_MAX_THREADS:
            p->max_threads = a.n;
            break;
        case B_THREAD_EXIT: drop_thread(thread); break;
        case B_SET_CONTEXT_MGR: a.o = (struct flat_object) {0}; err = become_manager(p, &a.o); break;
        case B_SET_CONTEXT_MGR_EXT: err = become_manager(p, &a.o); break;
        case B_ENABLE_ONEWAY_SPAM_DETECTION: break;
        case B_GET_EXTENDED_ERROR: a.error = thread->error; thread->error = (struct extended_error) {0}; break;
        case B_GET_NODE_DEBUG_INFO: {
            const uint64_t after = a.node.ptr;
            struct node *next = NULL;
            for (unsigned i = 0; i < p->nodes.size; i++)
                for (struct entry *e = p->nodes.slots[i]; e; e = e->next)
                    if (e->key > after && (!next || e->key < next->ptr)) next = e->value;
            a.node = next ? (struct node_debug_info) {next->ptr, next->cookie, next->has_strong, next->has_weak} : (struct node_debug_info) {0};
            break;
        }
        case B_GET_NODE_INFO_FOR_REF: {
            struct ref *r = find_ref(p, a.ref.handle, false);
            struct node *manager = p->context->manager;
            if (!manager || manager->proc != p) { err = _EPERM; break; }
            if (!r) { err = _EINVAL; break; }
            a.ref.strong = r->node->local_strong + r->node->internal_strong;
            a.ref.weak = r->node->local_weak;
            struct ref *other;
            list_for_each_entry(&r->node->refs, other, link) a.ref.weak++;
            break;
        }
        case B_FREEZE: {
            struct proc *q; err = _EINVAL;
            list_for_each_entry(&procs, q, link) if (q->pid == (pid_t_) a.freeze.pid) { q->frozen = a.freeze.enable; q->frozen_sync = false; err = 0; }
            break;
        }
        case B_GET_FROZEN_INFO: {
            struct proc *q; err = _EINVAL;
            list_for_each_entry(&procs, q, link) if (q->pid == (pid_t_) a.frozen.pid) { a.frozen.sync_recv = q->frozen_sync; a.frozen.async_recv = 0; err = 0; }
            break;
        }
        default: err = _EINVAL;
    }
    release_proc(p);
    leave();
    if (!err && answer && user_write(at, &a, size)) err = _EFAULT;
    return err;
}

struct dev_ops binder_dev = {
    .open = binder_open,
    .fd = {.poll = binder_poll, .mmap = binder_mmap, .ioctl_size = binder_ioctl_size, .ioctl = binder_ioctl, .close = binder_close, .flush = binder_flush},
};

// ---- for debugging ----------------------------------------------------------------------------

static void print_works(FILE *out, struct list *works) {
    static const char *const names[] = {[W_TXN] = "call", [W_COMPLETE] = "complete", [W_ERROR] = "error", [W_NODE] = "node",
        [W_CLEAR] = "clear", [W_DEAD] = "dead", [W_DEAD_AND_CLEAR] = "dead+clear"};
    struct work *w;
    int n = 0;
    list_for_each_entry(works, w, link) if (n++ < 8) fprintf(out, " %s", names[w->type]);
    if (n > 8) fprintf(out, " ... (%d)", n);
}
// Whoever has work or waits for an answer.
void binder_print(FILE *out) {
    lock(&big);
    struct proc *p;
    list_for_each_entry(&procs, p, link) {
        fprintf(out, "BINDER process %d%s%s threads %u+%u/%u todo:", p->pid, p->dead ? " dead" : "", p->frozen ? " frozen" : "", p->started, p->requested, p->max_threads);
        print_works(out, &p->todo);
        fprintf(out, "\n");
        struct thread *t;
        list_for_each_entry(&p->threads, t, link) {
            if (!t->stack && list_empty(&t->todo) && !t->ready) continue;
            fprintf(out, "BINDER  thread %d looper %d%s%s todo:", t->tid, t->looper, t->ready ? " ready" : "", list_empty(&t->waiting) ? "" : " waiting");
            print_works(out, &t->todo);
            for (struct txn *x = t->stack; x; x = x->to == t ? x->to_parent : x->from_parent)
                fprintf(out, " | %d:%d -> %d:%d code %#x", x->from ? x->from->proc->pid : 0, x->from ? x->from->tid : 0,
                    x->to_proc ? x->to_proc->pid : 0, x->to ? x->to->tid : 0, x->code);
            fprintf(out, "\n");
        }
    }
    fprintf(out, "BINDER END\n");
    unlock(&big);
    fflush(out);
}
