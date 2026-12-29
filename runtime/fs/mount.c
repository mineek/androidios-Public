#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "fs/path.h"
#include "fs/real.h"
#include "fs/fuse.h"
#include "kernel/task.h"

#define MAX_FILESYSTEMS 10
static const struct fs_ops *filesystems[MAX_FILESYSTEMS] = {
    &realfs,
    &procfs,
    &sysfs,
    &devptsfs,
    &tmpfs,
};

void fs_register(const struct fs_ops *fs) {
    for (unsigned i = 0; i < MAX_FILESYSTEMS; i++) {
        if (filesystems[i] == NULL) {
            filesystems[i] = fs;
            return;
        }
    }
    assert(!"reached filesystem limit");
}

// === MOUNT CACHE: Thread-local cache for mount lookups ===
// Most file operations use the same mount point (e.g., realfs at "/")
// Caching the last lookup can save repeated list traversals
static __thread struct mount *last_mount_cache = NULL;
static __thread uint64_t mount_cache_version = 0;
static uint64_t global_mount_version = 0;  // Incremented on mount/umount

// Check if cached mount is valid for given path
static inline bool mount_cache_check(struct mount *cached, const char *path) {
    if (cached == NULL)
        return false;
    if (cached->nested)                    // the path may be on one inside it
        return false;

    // Check if mount table changed (mount/umount invalidates cache)
    if (mount_cache_version != global_mount_version)
        return false;

    // Check if path is under cached mount point
    size_t n = strlen(cached->point);
    if (n == 0) {
        // Root mount: only cache if path doesn't start with any other mount point
        // For now, don't cache root mount lookups since they're ambiguous
        return false;
    }
    return (strncmp(path, cached->point, n) == 0 &&
            (path[n] == '/' || path[n] == '\0'));
}

struct mount *mount_find(char *path) {
    assert(path_is_normalized(path));

    // === FAST PATH: Check thread-local cache ===
    struct mount *cached = last_mount_cache;
    if (mount_cache_check(cached, path)) {
        // Cache hit - just increment refcount
        lock(&mounts_lock);
        cached->refcount++;
        unlock(&mounts_lock);
        return cached;
    }

    // === SLOW PATH: Full mount table search ===
    lock(&mounts_lock);
    struct mount *mount = NULL;
    assert(!list_empty(&mounts)); // this would mean there's no root FS mounted
    list_for_each_entry(&mounts, mount, mounts) {
        size_t n = strlen(mount->point);
        if (strncmp(path, mount->point, n) == 0 && (path[n] == '/' || path[n] == '\0')) {
            break;
        }
    }
    mount->refcount++;

    // Update cache
    last_mount_cache = mount;
    mount_cache_version = global_mount_version;

    unlock(&mounts_lock);
    return mount;
}

void mount_retain(struct mount *mount) {
    lock(&mounts_lock);
    mount->refcount++;
    unlock(&mounts_lock);
}

void mount_release(struct mount *mount) {
    lock(&mounts_lock);
    mount->refcount--;
    unlock(&mounts_lock);
}

int do_mount(const struct fs_ops *fs, const char *source, const char *point, const char *info, int flags) {
    struct mount *new_mount = malloc(sizeof(struct mount));
    if (new_mount == NULL)
        return _ENOMEM;
    new_mount->point = strdup(point);
    new_mount->source = strdup(source);
    new_mount->info = strdup(info);
    new_mount->flags = flags;
    new_mount->fs = fs;
    new_mount->data = NULL;
    new_mount->refcount = 0;
    static _Atomic uint64_t next_mount_id = 1;
    new_mount->id = atomic_fetch_add(&next_mount_id, 1);
    if (fs->mount) {
        int err = fs->mount(new_mount);
        if (err < 0) {
            free((void *) new_mount->point);
            free((void *) new_mount->source);
            free(new_mount);
            return err;
        }
    }

    // the list must stay in descending order of mount point length
    struct mount *mount;
    list_for_each_entry(&mounts, mount, mounts) {
        if (strlen(mount->point) <= strlen(new_mount->point))
            break;
    }
    list_add_before(&mount->mounts, &new_mount->mounts);
    new_mount->nested = false;
    list_for_each_entry(&mounts, mount, mounts) {
        size_t n = strlen(mount->point);
        if (mount != new_mount && !strncmp(mount->point, new_mount->point, n) && new_mount->point[n] == '/') mount->nested = true;
    }

    // Invalidate all mount caches
    global_mount_version++;

    return 0;
}

int mount_remove(struct mount *mount) {
    if (mount->refcount != 0)
        return _EBUSY;

    if (mount->fs->umount)
        mount->fs->umount(mount);
    list_remove(&mount->mounts);
    free((void *) mount->info);
    free((void *) mount->source);
    free((void *) mount->point);
    free(mount);

    // Invalidate all mount caches
    global_mount_version++;

    return 0;
}

int do_umount(const char *point) {
    struct mount *mount;
    bool found = false;
    list_for_each_entry(&mounts, mount, mounts) {
        if (strcmp(point, mount->point) == 0) {
            found = true;
            break;
        }
    }
    if (!found)
        return _EINVAL;
    return mount_remove(mount);
}

// Parse a comma-separated mount option list for an exact flag token.
bool mount_param_flag(const char *info, const char *flag) {
    size_t flag_len = strlen(flag);
    while (*info != '\0') {
        size_t token_len = strcspn(info, ",");
        if (token_len == flag_len && strncmp(info, flag, flag_len) == 0)
            return true;
        info += token_len;
        if (*info == ',')
            info++;
    }
    return false;
}

// === Bind mounts ===
// Another name for a directory or file: the start of a path is replaced before its
// mount is looked up. Lookups take no lock, so a table is never changed or freed, only
// succeeded by another; there are few of them.
struct binds { unsigned count; struct bind of[]; };
static struct binds *_Atomic binds;

static bool path_within(const char *path, const char *dir) {
    size_t n = strlen(dir);
    return !strncmp(path, dir, n) && (path[n] == '/' || path[n] == '\0');
}

// /storage is another directory for each process: what its user may see of it, and for
// the server of shared storage the files themselves.
static const char kStorage[] = "/storage";
static void replace(char *path, const char *from, const char *to) {
    const size_t a = strlen(from), b = strlen(to), rest = strlen(path + a);
    if (b + rest >= MAX_PATH) return;
    memmove(path + b, path + a, rest + 1);
    memcpy(path, to, b);
}
static const char *keep(const char *s) {               // there are few different ones
    static const char *kept[32];
    static lock_t kept_lock = LOCK_INITIALIZER;
    const char *found = NULL;
    lock(&kept_lock);
    for (int i = 0; i < 32 && !found; i++) {
        if (!kept[i]) kept[i] = strdup(s);
        if (kept[i] && !strcmp(kept[i], s)) found = kept[i];
    }
    unlock(&kept_lock);
    return found;
}

const struct bind *bind_resolve(char *path) {
    if (current && current->fs && current->fs->storage && path_within(path, kStorage)) replace(path, kStorage, current->fs->storage);
    const struct binds *table = atomic_load_explicit(&binds, memory_order_acquire);
    if (!table) return NULL;
    const struct bind *best = NULL;
    for (unsigned i = 0; i < table->count; i++)         // the innermost, and of those the last
        if (path_within(path, table->of[i].point) && (!best || strlen(table->of[i].point) >= strlen(best->point))) best = &table->of[i];
    if (best) replace(path, best->point, best->source);
    return best;
}

void bind_show(char *path, const struct bind *via) {
    if (via && path_within(path, via->source)) {
        char shown[MAX_PATH], back[MAX_PATH];
        strcpy(shown, path);
        replace(shown, via->source, via->point);
        strcpy(back, shown);
        bind_resolve(back);
        if (!strcmp(back, path)) strcpy(path, shown);  // not if it has been unmounted
    }
    const char *view = current && current->fs ? current->fs->storage : NULL;
    if (view && path_within(path, view)) replace(path, view, kStorage);
}

bool bind_inside(const char *path) {
    const struct binds *table = atomic_load_explicit(&binds, memory_order_acquire);
    for (unsigned i = 0; table && i < table->count; i++) if (path_within(table->of[i].point, path)) return true;
    return false;
}

// Holding mounts_lock.
static int bind_add(const char *source, const char *point) {
    const struct binds *old = binds;
    const unsigned n = old ? old->count : 0;
    struct binds *new = malloc(sizeof *new + (n + 1) * sizeof *new->of);
    if (!new) return _ENOMEM;
    if (n) memcpy(new->of, old->of, n * sizeof *new->of);
    new->of[n] = (struct bind) {strdup(point), strdup(source)};
    new->count = n + 1;
    atomic_store_explicit(&binds, new, memory_order_release);
    return 0;
}
static bool bind_remove(const char *point) {
    const struct binds *old = binds;
    unsigned at = old ? old->count : 0;
    while (at && strcmp(old->of[at - 1].point, point)) at--;
    if (!at--) return false;
    struct binds *new = malloc(sizeof *new + old->count * sizeof *new->of);
    if (!new) return false;
    memcpy(new->of, old->of, at * sizeof *new->of);
    memcpy(new->of + at, old->of + at + 1, (old->count - at - 1) * sizeof *new->of);
    new->count = old->count - 1;
    atomic_store_explicit(&binds, new, memory_order_release);
    return true;
}

#define MS_REMOUNT_ 0x20
#define MS_BIND_ 0x1000
#define MS_MOVE_ 0x2000
#define MS_REC_ 0x4000
#define MS_PROPAGATION_ 0x1e0000

// Filesystems are mounted before process 1 starts (android/boot.c); Android's further
// ones are tmpfs over a directory that is as good itself. There is one namespace. What
// a process with one of its own mounts (an app's view of storage, or to hide other apps
// from it) is for itself only, so it is not done. Nor is what init mounts: another /apex
// for the first services, which would be everyone's here.
static bool mounts_apart(void) { return current->pid == 1 || current->fs->own_mounts; }

dword_t sys_mount(addr_t source_addr, addr_t point_addr, addr_t type_addr, dword_t flags, addr_t data_addr) {
    char source_raw[MAX_PATH] = "", point_raw[MAX_PATH], type[100] = "";
    if (source_addr && user_read_string(source_addr, source_raw, sizeof(source_raw))) return _EFAULT;
    if (type_addr && user_read_string(type_addr, type, sizeof(type))) return _EFAULT;
    if (user_read_string(point_addr, point_raw, sizeof(point_raw))) return _EFAULT;
    STRACE("mount(\"%s\", \"%s\", \"%s\", %#x)", source_raw, point_raw, type, flags);
    if (!ns_capable(21)) return _EPERM;                 // CAP_SYS_ADMIN
    struct statbuf stat, source_stat;
    int err = generic_statat(AT_PWD, point_raw, &stat, true);
    if (!err && !strcmp(type, "fuse") && !(flags & (MS_BIND_ | MS_REMOUNT_ | MS_MOVE_ | MS_PROPAGATION_))) {
        char at[MAX_PATH], options[1024] = "";
        if (data_addr && user_read_string(data_addr, options, sizeof options)) return _EFAULT;
        if ((err = path_normalize(AT_PWD, point_raw, at, N_SYMLINK_FOLLOW)) < 0) return err;
        bind_resolve(at);
        lock(&mounts_lock);
        err = do_mount(&fusefs, source_raw, at, options, flags);
        unlock(&mounts_lock);
        return err;
    }
    if (err < 0 || !(flags & MS_BIND_) || flags & (MS_REMOUNT_ | MS_MOVE_ | MS_PROPAGATION_)) return err;
    if (mounts_apart()) {
        if (strcmp(point_raw, kStorage)) return 0;
        char view[MAX_PATH];
        if ((err = path_normalize(AT_PWD, source_raw, view, N_SYMLINK_FOLLOW)) < 0) return err;
        const char *kept = keep(view);
        if (kept) current->fs->storage = kept;
        return kept ? 0 : _ENOMEM;
    }
    if ((err = generic_statat(AT_PWD, source_raw, &source_stat, true)) < 0) return err;
    if (S_ISDIR(stat.mode) != S_ISDIR(source_stat.mode)) return _ENOTDIR;
    char source[MAX_PATH], source_name[MAX_PATH], point[MAX_PATH];
    if ((err = path_normalize(AT_PWD, source_raw, source, N_SYMLINK_FOLLOW)) < 0) return err;
    if ((err = path_normalize(AT_PWD, point_raw, point, N_SYMLINK_FOLLOW)) < 0) return err;
    if (!*point) return _EBUSY;
    strcpy(source_name, source);
    bind_resolve(source);
    lock(&mounts_lock);
    // What is mounted below the source is to be seen here, too; the names are resolved only once.
    const struct binds *before = binds;
    err = bind_add(source, point);
    for (unsigned i = 0; !err && flags & MS_REC_ && before && i < before->count; i++) {
        const struct bind *b = &before->of[i];
        char below[MAX_PATH];
        if (!path_within(b->point, source_name) || !strcmp(b->point, source_name) || strlen(b->point) - strlen(source_name) + strlen(point) >= MAX_PATH) continue;
        strcpy(below, b->point);
        replace(below, source_name, point);
        err = bind_add(b->source, below);
    }
    unlock(&mounts_lock);
    return err;
}

#define UMOUNT_NOFOLLOW_ 8
#define MNT_FORCE_ 1
#define MNT_DETACH_ 2

dword_t sys_umount2(addr_t target_addr, dword_t flags) {
    if (!ns_capable(21)) return _EPERM;                 // CAP_SYS_ADMIN
    char target_raw[MAX_PATH];
    if (user_read_string(target_addr, target_raw, sizeof(target_raw)))
        return _EFAULT;
    char target[MAX_PATH];
    int err = path_normalize(AT_PWD, target_raw, target,
            flags & UMOUNT_NOFOLLOW_ ? N_SYMLINK_NOFOLLOW : N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;

    lock(&mounts_lock);
    err = mounts_apart() || bind_remove(target) ? 0 : do_umount(target);
    if (err == _EBUSY && flags & (MNT_FORCE_ | MNT_DETACH_)) {
        // Files on it are open still. It has no name from now on, and stays in memory.
        struct mount *mount;
        list_for_each_entry(&mounts, mount, mounts) if (!strcmp(mount->point, target) && mount->fs == &fusefs) {
            fuse_abort(mount);
            list_remove(&mount->mounts);
            global_mount_version++;
            err = 0;
            break;
        }
    }
    if (err == _EINVAL) err = 0;           // one that sys_mount left out
    unlock(&mounts_lock);
    return err;
}

struct list mounts = {&mounts, &mounts};
lock_t mounts_lock = LOCK_INITIALIZER;
