// The maps of BPF, without its programs. Android's networking keeps in them what
// it would tell the kernel: which apps may use which network, and how much they
// did. The names are those of the files where a loader would have put them.
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/task.h"
#include "kernel/memory.h"
#include "fs/fd.h"
#include "fs/inode.h"
#include "android/bpf.h"
#include "platform/platform.h"

enum { MAP_CREATE, MAP_LOOKUP, MAP_UPDATE, MAP_DELETE, MAP_NEXT, PROG_LOAD, OBJ_PIN, OBJ_GET, PROG_ATTACH, PROG_DETACH, OBJ_INFO = 15, PROG_QUERY = 16, MAP_LOOKUP_DELETE = 21 };
enum { HASH = 1, ARRAY = 2, PERCPU_HASH = 5, PERCPU_ARRAY = 6, LRU_HASH = 9, LRU_PERCPU_HASH = 10, LPM_TRIE = 11, RINGBUF = 27 };

struct map {
    _Atomic unsigned refs;
    lock_t lock;
    uint32_t type, key, value, max, flags, id; char name[16];
    uint32_t stored;                       // bytes of a value: per CPU ones are kept once for each
    uint32_t count, room; char *entries;   // keys, each with its value; arrays have values alone
};
struct pin { struct pin *next; struct map *map; char path[]; };
static struct pin *pins;
static lock_t pins_lock = LOCK_INITIALIZER;

static void map_put(struct map *m) { if (atomic_fetch_sub(&m->refs, 1) == 1) { free(m->entries); free(m); } }
static int map_close(struct fd *fd) { map_put(fd->fs_data); return 0; }
// Android 17 maps the consumer position and, separately, the producer
// position followed by two views of the ring. No kernel programs produce
// events here, so all three stay empty.
static int map_mmap(struct fd *fd, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int UNUSED(flags)) {
    const struct map *m = fd->fs_data;
    if (m->type != RINGBUF) return _ENODEV;
    if ((prot & P_EXEC) || (offset && (prot & P_WRITE))) return _EPERM;
    const uint64_t unit = mem->page_size;
    // The Samsung client maps the producer index and data independently.
    if (offset < 0 || (uint64_t)offset > 2 * unit || offset % unit) return _EINVAL;
    uint64_t limit = unit;
    if (offset) limit += (2ull * m->max + unit - 1) / unit * unit;
    if ((uint64_t) offset == 2 * unit) limit -= unit;
    if (((uint64_t)pages << PAGE_BITS) > limit) return _EINVAL;
    return pt_map_nothing(mem, start, pages, prot);
}
static const struct fd_ops map_ops = {.close = map_close, .mmap = map_mmap};
static const struct fd_ops prog_ops = {0};

static int map_fd(struct map *m) {
    struct fd *fd = adhoc_fd_create(&map_ops);
    if (!fd) return _ENOMEM;
    atomic_fetch_add(&m->refs, 1);
    fd->fs_data = m; fd->stat.mode = S_IFREG | 0600; fd->stat.inode = 1ull << 41 | m->id;
    fd->flags = O_RDWR_; fd->inode = inode_get(fd->mount, fd->stat.inode);     // maps get locked
    return f_install(fd, O_CLOEXEC_);
}
static int prog_fd(void) {
    struct fd *fd = adhoc_fd_create(&prog_ops);
    if (!fd) return _ENOMEM;
    fd->stat.mode = S_IFREG | 0600;
    return f_install(fd, O_CLOEXEC_);
}

static bool is_array(const struct map *m) { return m->type == ARRAY || m->type == PERCPU_ARRAY; }
static int create(const uint32_t *a) {
    static _Atomic unsigned ids = 1;
    struct map *m = calloc(1, sizeof *m);
    if (!m) return _ENOMEM;
    atomic_init(&m->refs, 0); lock_init(&m->lock);
    m->type = a[0]; m->key = a[1]; m->value = a[2]; m->max = a[3]; m->flags = a[4]; m->id = atomic_fetch_add(&ids, 1);
    memcpy(m->name, a + 7, 15);
    const bool percpu = m->type == PERCPU_HASH || m->type == PERCPU_ARRAY || m->type == LRU_PERCPU_HASH;
    m->stored = percpu ? ((m->value + 7) & ~7u) * platform_guest_cpu_count() : m->value;
    int err = m->key > 512 || m->value > 1 << 16 || (is_array(m) && m->key != 4) || !m->max ? _EINVAL : 0;
    if (!err && is_array(m) && !(m->entries = calloc(m->max, m->stored))) err = _ENOMEM;
    if (!err) err = map_fd(m);
    if (err < 0) { free(m->entries); free(m); }
    return err;
}

static int find(const struct map *m, const char *key) {
    const size_t size = m->key + m->stored;
    for (uint32_t i = 0; i < m->count; i++) if (!memcmp(m->entries + i * size, key, m->key)) return i;
    return -1;
}

static int element(int cmd, const uint64_t *a) {
    struct fd *fd = f_get_retain((int) a[0]);
    if (!fd) return _EBADF;
    if (fd->ops != &map_ops) { fd_close(fd); return _EINVAL; }
    struct map *m = fd->fs_data;
    if (m->type == RINGBUF) { fd_close(fd); return _EINVAL; }
    const size_t size = m->key + m->stored;
    char key[512], *value = malloc(m->stored + 1);
    int err = !value ? _ENOMEM : (cmd != MAP_NEXT || a[1]) && user_read(a[1], key, m->key) ? _EFAULT : 0;
    if (!err && cmd == MAP_UPDATE && user_read(a[2], value, m->stored)) err = _EFAULT;
    if (err) { free(value); fd_close(fd); return err; }
    lock(&m->lock);
    if (is_array(m)) {
        uint32_t i = 0;
        if (cmd != MAP_NEXT || a[1]) memcpy(&i, key, 4);
        if (cmd == MAP_NEXT) {
            i = !a[1] || i >= m->max ? 0 : i + 1;
            if (i >= m->max) err = _ENOENT; else memcpy(key, &i, 4);
        } else if (i >= m->max) err = cmd == MAP_UPDATE ? _E2BIG : _ENOENT;
        else if (cmd == MAP_LOOKUP) memcpy(value, m->entries + (size_t) i * m->stored, m->stored);
        else if (cmd == MAP_UPDATE) { if (a[3] == 1) err = _EEXIST; else memcpy(m->entries + (size_t) i * m->stored, value, m->stored); }
        else err = _EINVAL;
    } else {
        int i = cmd == MAP_NEXT && !a[1] ? -1 : find(m, key);
        if (cmd == MAP_NEXT) {             // an unknown key means from the start
            if ((uint32_t) (i + 1) >= m->count) err = _ENOENT; else memcpy(key, m->entries + (i + 1) * size, m->key);
        } else if (cmd == MAP_UPDATE) {
            if (i >= 0 && a[3] == 1) err = _EEXIST;
            else if (i < 0 && a[3] == 2) err = _ENOENT;
            else if (i < 0 && m->count >= m->max) {
                if (m->type == LRU_HASH || m->type == LRU_PERCPU_HASH) { memmove(m->entries, m->entries + size, --m->count * size); } else err = _E2BIG;
            }
            if (!err && i < 0 && m->count == m->room) {
                char *more = realloc(m->entries, (m->room * 2 + 8) * size);
                if (more) { m->entries = more; m->room = m->room * 2 + 8; } else err = _ENOMEM;
            }
            if (!err) {
                if (i < 0) { i = m->count++; memcpy(m->entries + i * size, key, m->key); }
                memcpy(m->entries + i * size + m->key, value, m->stored);
            }
        } else if (i < 0) err = _ENOENT;
        else {
            if (cmd != MAP_DELETE) memcpy(value, m->entries + i * size + m->key, m->stored);
            if (cmd != MAP_LOOKUP) { m->count--; memmove(m->entries + i * size, m->entries + (i + 1) * size, (m->count - i) * size); }
        }
    }
    unlock(&m->lock);
    if (!err && cmd == MAP_NEXT && user_write(a[2], key, m->key)) err = _EFAULT;
    if (!err && (cmd == MAP_LOOKUP || cmd == MAP_LOOKUP_DELETE) && user_write(a[2], value, m->stored)) err = _EFAULT;
    free(value); fd_close(fd);
    return err;
}

static struct pin *find_pin(const char *path) {
    struct pin *p = pins;
    while (p && strcmp(p->path, path)) p = p->next;
    return p;
}
// Those of the network exist, and do nothing.
static bool is_prog(const char *path) {
    return strstr(path, "/prog_") && (!strncmp(path, "/sys/fs/bpf/net", 15) || !strncmp(path, "/sys/fs/bpf/tethering", 21));
}

static int pin(int cmd, const uint64_t *a) {
    char path[256];
    if (user_read_string(a[0], path, sizeof path)) return _EFAULT;
    int err = _ENOENT;
    lock(&pins_lock);
    struct pin *p = find_pin(path);
    if (cmd == OBJ_PIN) {
        struct fd *fd = f_get((int) a[1]);
        if (p) err = _EEXIST;
        else if (!fd || fd->ops != &map_ops) err = _EBADF;
        else if (!(p = malloc(sizeof *p + strlen(path) + 1))) err = _ENOMEM;
        else {
            strcpy(p->path, path); p->map = fd->fs_data; atomic_fetch_add(&p->map->refs, 1);
            p->next = pins; pins = p; err = 0;
        }
    } else if (p) err = map_fd(p->map);
    else if (is_prog(path)) err = prog_fd();
    unlock(&pins_lock);
    return err;
}

int_t sys_bpf(int_t cmd, addr_t attr, uint_t size) {
    uint64_t a[16] = {0};
    if (user_read(attr, a, size < sizeof a ? size : sizeof a)) return _EFAULT;
    switch (cmd) {
        case MAP_CREATE: return create((uint32_t *) a);
        case MAP_LOOKUP: case MAP_UPDATE: case MAP_DELETE: case MAP_NEXT: case MAP_LOOKUP_DELETE: return element(cmd, a);
        case OBJ_PIN: case OBJ_GET: return pin(cmd, a);
        case PROG_LOAD: return prog_fd();
        case PROG_ATTACH: case PROG_DETACH: return 0;
        case OBJ_INFO: {
            struct { uint32_t fd, size; uint64_t at; } *i = (void *) a;
            struct { uint32_t type, id, key, value, max, flags; char name[16]; char rest[48]; } info = {0};
            struct fd *fd = f_get(i->fd);
            if (!fd || (fd->ops != &map_ops && fd->ops != &prog_ops)) return _EBADF;
            if (fd->ops == &map_ops) {
                const struct map *m = fd->fs_data;
                info.type = m->type; info.id = m->id; info.key = m->key; info.value = m->value; info.max = m->max; info.flags = m->flags;
                memcpy(info.name, m->name, 16);
            }
            if (i->size > sizeof info) i->size = sizeof info;
            return user_write(i->at, &info, i->size) || user_put(attr + 4, i->size) ? _EFAULT : 0;
        }
    }
    return _EINVAL;
}

// ---- the names as files: some are looked at before they are used ------------------

static int bpf_stat(struct mount *UNUSED(mount), const char *path, struct statbuf *stat) {
    static const char *const dirs[] = {"", "/net_shared", "/net_private", "/netd_shared", "/netd_readonly", "/tethering", "/loader"};
    char full[300];
    *stat = (struct statbuf) {.mode = S_IFDIR | S_ISVTX | 0777, .nlink = 1, .inode = 1};
    for (unsigned i = 0; i < sizeof dirs / sizeof *dirs; i++) if (!strcmp(path, dirs[i])) { stat->inode = i + 1; return 0; }
    if (strlen(path) > 256) return _ENOENT;
    snprintf(full, sizeof full, "/sys/fs/bpf%s", path);
    stat->gid = 1000;
    stat->mode = S_IFREG | 0440;
    if (is_prog(full) || !strcmp(path, "/netd_shared/mainline_done")) return 0;
    lock(&pins_lock);
    const struct pin *p = find_pin(full);
    if (p) { stat->mode = S_IFREG | 0660; stat->inode = 100 + p->map->id; }
    unlock(&pins_lock);
    return p ? 0 : _ENOENT;
}
struct name { struct statbuf stat; char path[]; };
static int name_close(struct fd *fd) { free(fd->fs_data); return 0; }
static const struct fd_ops name_ops = {.close = name_close};
static struct fd *bpf_open(struct mount *mount, const char *path, int UNUSED(flags), int UNUSED(mode)) {
    struct statbuf stat;
    const int err = bpf_stat(mount, path, &stat);
    if (err) return ERR_PTR(err);
    struct name *n = malloc(sizeof *n + strlen(path) + 1);
    struct fd *fd = n ? fd_create(&name_ops) : NULL;
    if (!fd) { free(n); return ERR_PTR(_ENOMEM); }
    n->stat = stat; strcpy(n->path, path); fd->fs_data = n;
    return fd;
}
static int bpf_fstat(struct fd *fd, struct statbuf *stat) { *stat = ((struct name *) fd->fs_data)->stat; return 0; }
static int bpf_getpath(struct fd *fd, char *buf) { strcpy(buf, ((struct name *) fd->fs_data)->path); return 0; }
const struct fs_ops bpffs = {.name = "bpf", .magic = 0xcafe4a11, .close = name_close, .open = bpf_open, .stat = bpf_stat, .fstat = bpf_fstat, .getpath = bpf_getpath};
