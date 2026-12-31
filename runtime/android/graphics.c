#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include "debug.h"
#include "kernel/calls.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/poll.h"
#include "gpu/metal.h"
#include "native/native_mem.h"
#include "android/graphics.h"
#include "android/web.h"

// ---- buffers -----------------------------------------------------------------

struct gbuf {
    _Atomic unsigned refs;                 // open descriptions and mappings
    struct surface surface;
    uint64_t usage, id;
    lock_t lock;                           // of meta
    char meta[GFX_META_SIZE];
};
struct mapping { struct mapping *next; struct mem *mem; struct gbuf *gbuf; unsigned count; };
static struct mapping *mappings;
static lock_t mappings_lock = LOCK_INITIALIZER;     // inside of it: mem->lock

static void gbuf_put(struct gbuf *g) {
    if (atomic_fetch_sub(&g->refs, 1) != 1) return;
    surface_free(&g->surface);
    free(g);
}
static int gbuf_close(struct fd *fd) { gbuf_put(fd->fs_data); return 0; }
static off_t_ gbuf_lseek(struct fd *fd, off_t_ off, int whence) {      // tells the size, as a dma-buf does
    const struct gbuf *g = fd->fs_data;
    return off ? _EINVAL : whence == LSEEK_END ? (off_t_) g->surface.size : whence == LSEEK_SET ? 0 : _EINVAL;
}
static const struct fd_ops gbuf_ops = {.close = gbuf_close, .lseek = gbuf_lseek};

static void describe(const struct gbuf *g, struct gfx_buffer *b) {
    const struct surface *s = &g->surface;
    *b = (struct gfx_buffer) {.width = s->width, .height = s->height, .layers = s->layers, .format = s->format, .usage = g->usage,
        .planes = s->planes, .linear = s->linear, .size = s->size, .id = g->id};
    memcpy(b->offset, s->offset, sizeof b->offset); memcpy(b->pitch, s->stride, sizeof b->pitch);
}

static int alloc(addr_t arg) {
    static _Atomic uint64_t ids = 1;
    struct gfx_buffer b;
    if (user_get(arg, b)) return _EFAULT;
    struct gbuf *g = calloc(1, sizeof *g);
    if (!g) return _ENOMEM;
    atomic_init(&g->refs, 1); lock_init(&g->lock);
    g->usage = b.usage; g->id = atomic_fetch_add(&ids, 1);
    g->surface = (struct surface) {.width = b.width, .height = b.height, .layers = b.layers, .format = b.format,
        .linear = b.usage & 0xff, .storage = b.usage & GFX_USAGE_STORAGE};
    if (!surface_new(&g->surface)) { free(g); return _ENOMEM; }
    struct fd *fd = adhoc_fd_create(&gbuf_ops);
    if (!fd) { gbuf_put(g); return _ENOMEM; }
    fd->fs_data = g; fd->stat.mode = S_IFREG | 0600; fd->stat.size = g->surface.size; fd->stat.inode = 1ull << 40 | g->id;
    describe(g, &b);
    if (user_put(arg, b)) { fd_close(fd); return _EFAULT; }
    return f_install(fd, O_CLOEXEC_);
}

static struct gbuf *gbuf_of(struct fd *fd) { return fd && fd->ops == &gbuf_ops ? fd->fs_data : NULL; }
const struct surface *graphics_surface(int n) { struct gbuf *g = gbuf_of(f_get(n)); return g ? &g->surface : NULL; }

static void unlist(struct mem *mem, struct gbuf *g) {
    write_wrlock(&mem->lock);
    nmem_unmap(mem, PAGE((addr_t) g->surface.cpu), PAGE(g->surface.size));
    write_wrunlock(&mem->lock);
}

static uint64_t map(struct gbuf *g) {
    struct mem *mem = current->mem;
    if (!mem->nm) return (uint64_t) (int64_t) _ENODEV;
    lock(&mappings_lock);
    struct mapping *m = mappings;
    while (m && (m->mem != mem || m->gbuf != g)) m = m->next;
    int err = 0;
    if (m) m->count++;
    else if (!(m = malloc(sizeof *m))) err = _ENOMEM;
    else {
        write_wrlock(&mem->lock);
        err = nmem_map_foreign(mem, PAGE((addr_t) g->surface.cpu), PAGE(g->surface.size));
        write_wrunlock(&mem->lock);
        if (err < 0) free(m);
        else { *m = (struct mapping) {mappings, mem, g, 1}; mappings = m; atomic_fetch_add(&g->refs, 1); }
    }
    unlock(&mappings_lock);
    return err < 0 ? (uint64_t) (int64_t) err : (uint64_t) g->surface.cpu;
}
static int unmap(struct gbuf *g) {
    struct mapping *gone = NULL;
    lock(&mappings_lock);
    for (struct mapping **p = &mappings; *p; p = &(*p)->next)
        if ((*p)->mem == current->mem && (*p)->gbuf == g) {
            if (!--(*p)->count) { gone = *p; *p = gone->next; unlist(current->mem, g); }
            break;
        }
    unlock(&mappings_lock);
    if (gone) { free(gone); gbuf_put(g); }
    return 0;
}
void graphics_process_gone(struct mem *mem) {
    struct mapping *gone = NULL;
    if (!mappings) return;
    lock(&mappings_lock);
    for (struct mapping **p = &mappings; *p; ) {
        struct mapping *m = *p;
        if (m->mem != mem) { p = &m->next; continue; }
        *p = m->next; m->next = gone; gone = m;
        unlist(mem, m->gbuf);
    }
    unlock(&mappings_lock);
    while (gone) { struct mapping *m = gone; gone = m->next; gbuf_put(m->gbuf); free(m); }
}

static int meta(struct gbuf *g, addr_t at, uint64_t size, bool set) {
    char copy[GFX_META_SIZE];
    if (size > sizeof copy) return _EINVAL;
    if (set && user_read(at, copy, size)) return _EFAULT;
    lock(&g->lock);
    if (set) memcpy(g->meta, copy, size); else memcpy(copy, g->meta, size);
    unlock(&g->lock);
    return !set && user_write(at, copy, size) ? _EFAULT : 0;
}

// ---- sync files ----------------------------------------------------------------

#define POINTS 16
struct point { void *event; uint64_t value; };
struct sync {
    _Atomic unsigned refs;                 // the description, and points still to come
    lock_t lock;
    struct fd *fd;                         // NULL once it is closed
    _Atomic unsigned left; uint64_t when;          // points still to come, and when the last one did
    void *joined;                          // for Vulkan: reaches 1 when all points have been reached
    unsigned n; struct point point[POINTS];
    struct list link; pid_t_ pid; char name[16];       // for graphics_print()
};
static struct list syncs = LIST_INITIALIZER(syncs);
static lock_t syncs_lock = LOCK_INITIALIZER;
static uint64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }

static void sync_put(struct sync *s) {
    if (atomic_fetch_sub(&s->refs, 1) != 1) return;
    lock(&syncs_lock); list_remove(&s->link); unlock(&syncs_lock);
    for (unsigned i = 0; i < s->n; i++) event_release(s->point[i].event);
    if (s->joined) event_release(s->joined);
    free(s);
}
static void reached(void *arg) {
    struct sync *s = arg;
    lock(&s->lock);
    if (!--s->left) {
        s->when = now();
        if (s->joined) event_signal(s->joined, 1);
        if (s->fd) poll_wakeup(s->fd, POLL_READ);
    }
    unlock(&s->lock);
    sync_put(s);
}
static int sync_close(struct fd *fd) {
    struct sync *s = fd->fs_data;
    lock(&s->lock); s->fd = NULL; unlock(&s->lock);
    sync_put(s);
    return 0;
}
static int sync_poll(struct fd *fd) {
    // Without the lock: who polls holds the lock of the poll, which reached() takes while it has ours.
    struct sync *s = fd->fs_data;
    return s->left ? 0 : POLL_READ;
}

static const struct fd_ops sync_ops;
// Takes the points, each with a reference of its event.
static int sync_new(const struct point *points, unsigned n) {
    struct sync *s = calloc(1, sizeof *s);
    struct fd *fd = s ? adhoc_fd_create(&sync_ops) : NULL;
    if (!fd) { free(s); for (unsigned i = 0; i < n; i++) event_release(points[i].event); return _ENOMEM; }
    lock_init(&s->lock);
    memcpy(s->point, points, n * sizeof *points);
    s->n = s->left = n; s->fd = fd; s->when = now();
    atomic_init(&s->refs, n + 1);
    fd->fs_data = s; fd->stat.mode = S_IFREG | 0600;
    s->pid = current->pid; strcpy(s->name, current->comm);
    lock(&syncs_lock); list_add_tail(&syncs, &s->link); unlock(&syncs_lock);
    for (unsigned i = 0; i < n; i++) event_notify(points[i].event, points[i].value, reached, s);
    return f_install(fd, O_CLOEXEC_);
}
// The fences that have not been reached, oldest first.
void graphics_print(FILE *out) {
    struct sync *s;
    lock(&syncs_lock);
    list_for_each_entry(&syncs, s, link) if (s->left) {
        fprintf(out, "FENCE %.1f s old, by %d %s, %s:", (now() - s->when) / 1e9, s->pid, s->name, s->fd ? "open" : "closed");
        for (unsigned i = 0; i < s->n; i++)
            fprintf(out, " %p at %llu of %llu", s->point[i].event, (unsigned long long) event_value(s->point[i].event), (unsigned long long) s->point[i].value);
        fputc('\n', out);
    }
    fprintf(out, "FENCES END\n");
    unlock(&syncs_lock);
}
static struct sync *sync_of(struct fd *fd) { return fd && fd->ops == &sync_ops ? fd->fs_data : NULL; }

int graphics_sync_export(void *event, uint64_t value) {
    struct point p = {event, value};
    if (event_reached(event, value)) return sync_new(NULL, 0);
    event_retain(event);
    return sync_new(&p, 1);
}

// An event that tells when a sync file is done, with a reference.
static void *sync_event(struct sync *s, uint64_t *value) {
    lock(&s->lock);
    void *e = NULL;
    *value = 1;
    if (s->n == 1) { e = s->point[0].event; *value = s->point[0].value; }
    else {
        if (!s->joined) { s->joined = event_new(); if (!s->left) event_signal(s->joined, 1); }
        e = s->joined;
    }
    event_retain(e);
    unlock(&s->lock);
    return e;
}
void *graphics_sync_import(int n, uint64_t *value) {
    struct sync *s = sync_of(f_get(n));
    void *e = s ? sync_event(s, value) : NULL;
    if (e) f_close(n);                     // the driver takes it over
    return e;
}

struct sync_merge_data { char name[32]; int32_t fd2, fence; uint32_t flags, pad; };
struct sync_file_info { char name[32]; int32_t status; uint32_t flags, count, pad; uint64_t infos; };
struct sync_fence_info { char object[32], driver[32]; int32_t status; uint32_t flags; uint64_t when; };
#define SYNC_IOC_MERGE 0xc0303e03
#define SYNC_IOC_FILE_INFO 0xc0383e04
#define SYNC_IOC_SET_DEADLINE 0x40103e05
static ssize_t sync_ioctl_size(int cmd) {
    switch ((uint32_t) cmd) {
        case SYNC_IOC_MERGE: return sizeof(struct sync_merge_data);
        case SYNC_IOC_FILE_INFO: return sizeof(struct sync_file_info);
        case SYNC_IOC_SET_DEADLINE: return 16;
    }
    return -1;
}
static void collect(struct sync *s, struct point *p, unsigned *n) {
    for (unsigned i = 0; i < s->n; i++) {
        unsigned k = 0;
        if (event_reached(s->point[i].event, s->point[i].value)) continue;
        while (k < *n && p[k].event != s->point[i].event) k++;
        if (k < *n) { if (p[k].value < s->point[i].value) p[k].value = s->point[i].value; continue; }
        p[(*n)++] = (struct point) {event_retain(s->point[i].event), s->point[i].value};
    }
}
static int sync_ioctl(struct fd *fd, int cmd, void *arg) {
    struct sync *s = fd->fs_data;
    switch ((uint32_t) cmd) {
        case SYNC_IOC_MERGE: {
            struct sync_merge_data *m = arg;
            struct sync *other = sync_of(f_get(m->fd2));
            struct point p[POINTS * 2]; unsigned n = 0;
            if (!other) return _ENOENT;
            collect(s, p, &n); collect(other, p, &n);
            if (n > POINTS) {              // never seen; the rest is waited for as one
                struct sync *all[2] = {s, other};
                for (unsigned i = 0; i < n; i++) event_release(p[i].event);
                for (n = 0; n < 2; n++) p[n].event = sync_event(all[n], &p[n].value);
            }
            m->fence = sync_new(p, n);
            return m->fence < 0 ? m->fence : 0;
        }
        case SYNC_IOC_FILE_INFO: {
            struct sync_file_info *i = arg;
            lock(&s->lock);
            struct sync_fence_info f = {.object = "metal", .driver = "metal", .status = !s->left, .when = s->left ? 0 : s->when};
            unlock(&s->lock);
            const bool room = i->count >= 1 && i->infos;
            strcpy(i->name, "metal"); i->status = f.status; i->flags = 0; i->count = 1;
            return room && user_put(i->infos, f) ? _EFAULT : 0;
        }
    }
    return 0;
}
static const struct fd_ops sync_ops = {.close = sync_close, .poll = sync_poll, .ioctl_size = sync_ioctl_size, .ioctl = sync_ioctl};

// ---- the screen ------------------------------------------------------------------

static struct gfx_screen screen = {1080, 2340, 440, 16666667};
static lock_t vsync_lock = LOCK_INITIALIZER;
static cond_t vsync_cond = COND_INITIALIZER;
static uint64_t vsync_when;
static _Atomic bool have_display;

static void tick(uint64_t when, bool display) {
    lock(&vsync_lock);
    // The fallback timer can wake after the first real display callback.
    // Only the display may publish timestamps from that point on.
    if (display) have_display = true;
    if (display || !have_display) {
        vsync_when = when;
        notify(&vsync_cond);
    }
    unlock(&vsync_lock);
}
void graphics_vsync(uint64_t when) {
    // While the device sleeps Android's clock goes on, but not the host's timers.
    static int64_t slept;
    const int64_t ahead = clock_gettime_nsec_np(CLOCK_MONOTONIC) - clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (slept && ahead - slept > 20000000) tasks_clock_jumped();
    slept = ahead;
    tick(when, true);
}
static void *timer(void *UNUSED(arg)) {
#ifdef __APPLE__
    pthread_setname_np("vsync");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    for (uint64_t next = now(); !have_display; ) {
        next += screen.period;
        const int64_t left = next - now();
        if (left > 0) nanosleep(&(struct timespec) {left / 1000000000, left % 1000000000}, NULL); else next = now();
        tick(next, false);
    }
    return NULL;
}
void graphics_screen(unsigned width, unsigned height, unsigned dpi, unsigned millihertz) {
    screen = (struct gfx_screen) {width, height, dpi, 1000000000000ull / millihertz};
    screen_resize(width, height);
}

static int vsync(addr_t arg) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    if (!have_display) { extern void start_timer(void); pthread_once(&once, start_timer); }
    lock(&vsync_lock);
    const uint64_t last = vsync_when;
    int err = 0;
    while (vsync_when == last && !err) err = wait_for(&vsync_cond, &vsync_lock, NULL);
    struct gfx_vsync v = {.when = vsync_when, .period = screen.period};
    unlock(&vsync_lock);
    return err ? err : user_put(arg, v) ? _EFAULT : 0;
}
void start_timer(void) { pthread_t t; if (!pthread_create(&t, NULL, timer, NULL)) pthread_detach(t); }

#define LAYERS 128
static int draw(addr_t arg) {
    static void *done;
    static uint64_t frames;
    static lock_t draw_lock = LOCK_INITIALIZER;
    struct gfx_draw d;
    if (user_get(arg, d)) return _EFAULT;
    if (d.count > LAYERS) return _E2BIG;
    // Most frames have 3-5 layers. Keep those on the stack.
    enum { LOCAL = 8 };
    struct gfx_layer local_in[LOCAL], *in = local_in;
    struct screen_layer local_out[LOCAL], *out = local_out;
    if (d.count > LOCAL) {
        in = malloc(d.count * sizeof *in);
        out = malloc(d.count * sizeof *out);
        if (!in || !out) { free(in); free(out); return _ENOMEM; }
    }
    memset(out, 0, d.count * sizeof *out);
    int err = user_read((addr_t) d.layers, in, d.count * sizeof *in) ? _EFAULT : 0;
    struct fd *held[LAYERS]; unsigned n = 0, pages = 0;
    struct web_place place[8];
    for (unsigned i = 0; i < d.count && !err; i++) {
        struct screen_layer *o = &out[i];
        memcpy(o->color, in[i].color, sizeof o->color); memcpy(o->crop, in[i].crop, sizeof o->crop); memcpy(o->frame, in[i].frame, sizeof o->frame);
        o->alpha = in[i].alpha; o->transform = in[i].transform; o->blend = in[i].blend;
        if (in[i].buffer >= 0) {
            struct fd *fd = f_get_retain(in[i].buffer);
            struct gbuf *g = gbuf_of(fd);
            if (!g) { if (fd) fd_close(fd); err = _EBADF; break; }
            held[n++] = fd;                // the command buffer keeps the textures from here on
            o->surface = &g->surface;
            const struct surface *f = o->surface;
            if (pages < 8 && f->width == WEB_MARK && f->height == WEB_MARK && f->linear && f->cpu && (f->format == FORMAT_RGBA_8888 || f->format == FORMAT_RGBX_8888) &&
                    web_marked((const uint32_t *) ((const char *) f->cpu + f->offset[0]), f->stride[0], &place[pages])) {
                // All of the page, also what Android cut off.
                const float x = (o->frame[2] - o->frame[0]) / (o->crop[2] - o->crop[0]), y = (o->frame[3] - o->frame[1]) / (o->crop[3] - o->crop[1]);
                float *all = place[pages].frame;
                all[0] = o->frame[0] - o->crop[0] * x; all[1] = o->frame[1] - o->crop[1] * y;
                all[2] = all[0] + WEB_MARK * x; all[3] = all[1] + WEB_MARK * y;
                o->through = true;
                // Windows that open or close can be nothing for a moment.
                if (isfinite(all[0]) && isfinite(all[1]) && all[2] - all[0] >= 1 && all[3] - all[1] >= 1 && isfinite(all[2]) && isfinite(all[3])) pages++;
            }
        }
        struct sync *s = in[i].fence >= 0 ? sync_of(f_get(in[i].fence)) : NULL;
        if (s) o->wait = sync_event(s, &o->wait_value);
    }
    if (!err) {
        lock(&draw_lock);
        static unsigned had;
        if (web_shown && (pages || had)) web_shown(place, pages);
        had = pages;
        if (!done) done = event_new();
        const uint64_t f = ++frames;
        static bool timing;
        if (f == 1) timing = getenv("LX_FRAME_TIMING") != NULL;
        const uint64_t start = timing ? now() : 0;
        screen_draw(out, d.count, done, f, timing);
        if (timing) printk("FRAME: %llu us, %u layers, %llu us submit, %u threads\n",
            (unsigned long long) (start / 1000), d.count, (unsigned long long) ((now() - start) / 1000), task_thread_count());
        unlock(&draw_lock);
        // The guest display hands a completed frame to Core Animation.
        // Return independently owned fences at that GPU boundary. Waiting
        // for physical scanout here makes SurfaceFlinger skip the next vsync.
        d.released = graphics_sync_export(done, f);
        d.shown = graphics_sync_export(done, f);
        if (user_put(arg, d)) err = _EFAULT;
    }
    for (unsigned i = 0; i < d.count; i++) if (out[i].wait) event_release(out[i].wait);
    while (n) fd_close(held[--n]);
    if (d.count > LOCAL) { free(in); free(out); }
    return err;
}

uint64_t graphics_call(const uint64_t *x) {
    int64_t r = _EINVAL;
    switch (x[0]) {
        case GFX_ALLOC: return (int64_t) alloc(x[1]);
        case GFX_SCREEN: return (int64_t) (user_put(x[1], screen) ? _EFAULT : 0);
        case GFX_DRAW: return (int64_t) draw(x[1]);
        case GFX_VSYNC: return (int64_t) vsync(x[1]);
        case GFX_INFO: case GFX_MAP: case GFX_UNMAP: case GFX_META: break;
        default: return r;
    }
    struct fd *fd = f_get_retain((int) x[1]);
    struct gbuf *g = gbuf_of(fd);
    if (!g) r = _EBADF;
    else if (x[0] == GFX_MAP) r = map(g);
    else if (x[0] == GFX_UNMAP) r = unmap(g);
    else if (x[0] == GFX_META) r = meta(g, x[2], x[3], x[4]);
    else { struct gfx_buffer b; describe(g, &b); r = user_put(x[2], b) ? _EFAULT : 0; }
    if (fd) fd_close(fd);
    return r;
}
