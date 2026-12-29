#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/path.h"
#include "fs/poll.h"
#include "fs/proc.h"
#include "android/cgroup.h"

struct cgroup {
    char name[64];
    struct cgroup *parent, *children, *next;
    unsigned refs;              // open files and children; freed when removed and without
    bool removed, frozen;
    ino_t inode;
    mode_t_ mode; uid_t_ uid, gid;
};
enum { DIR_, PROCS, THREADS, KILL, FREEZE, EVENTS, CONTROLLERS, SUBTREE, TYPE, FILES };
static const char *const names[FILES] = {"", "cgroup.procs", "cgroup.threads", "cgroup.kill", "cgroup.freeze", "cgroup.events",
    "cgroup.controllers", "cgroup.subtree_control", "cgroup.type"};

// An open file: fd->fs_data
struct cgfile { struct cgroup *cg; int file; bool changed; struct fd *fd; struct cgfile *next; };

// Guards the tree, tgroup->cgroup and the list of open files. Taken after pids_lock.
static lock_t cg_lock = LOCK_INITIALIZER;
static struct cgroup root = {.inode = 1, .mode = S_IFDIR | 0755};
static struct cgfile *watched;              // cgroup.events
static ino_t next_inode = 2;

static bool within(struct cgroup *cg, struct cgroup *top) {
    for (; cg; cg = cg->parent) if (cg == top) return true;
    return false;
}
static struct cgroup *of(struct tgroup *group) { return group->cgroup ? group->cgroup : &root; }
static bool frozen(struct cgroup *cg) {
    for (; cg; cg = cg->parent) if (cg->frozen) return true;
    return false;
}

// Calls it for every process below top. pids_lock and cg_lock are held.
static int each(struct cgroup *top, bool deep, void (*f)(struct task *leader, void *arg), void *arg) {
    int n = 0;
    for (unsigned pid = next_task_pid_locked(1); pid; pid = next_task_pid_locked(pid + 1)) {
        struct task *task = pid_get_task(pid);
        if (!task || !task->group || task != task->group->leader) continue;
        struct cgroup *cg = of(task->group);
        if (cg != top && !(deep && within(cg, top))) continue;
        n++;
        if (f) f(task, arg);
    }
    return n;
}

static void freeze_one(struct task *leader, void *UNUSED(arg)) {
    struct tgroup *group = leader->group;
    const bool now = frozen(of(group));
    lock(&group->lock);
    const bool was = group->frozen;
    group->frozen = now;
    if (was && !now) notify(&group->stopped_cond);
    unlock(&group->lock);
    if (now && !was) {
        struct task *t;
        list_for_each_entry(&group->threads, t, group_links) cpu_poke(&t->cpu);
    }
}
static void kill_one(struct task *leader, void *UNUSED(arg)) { send_signal(leader, SIGKILL_, SIGINFO_NIL); }
static void list_one(struct task *leader, void *buf) { proc_printf(buf, "%d\n", leader->pid); }

// Says that something changed to who polls the events of cg or a group above it.
static void changed(struct cgroup *cg) {
    for (struct cgfile *w = watched; w; w = w->next)
        if (within(cg, w->cg)) { w->changed = true; poll_wakeup(w->fd, POLL_PRI | POLL_ERR); }
}

void cgroup_exit(struct tgroup *group) {
    lock(&cg_lock);
    struct cgroup *cg = group->cgroup;
    group->cgroup = NULL;
    if (cg) changed(cg);
    unlock(&cg_lock);
}

static void path_of(struct cgroup *cg, char *buf, size_t size) {
    if (!cg->parent) { buf[0] = 0; return; }
    path_of(cg->parent, buf, size);
    size_t n = strlen(buf); snprintf(buf + n, size - n, "/%s", cg->name);
}
void cgroup_show(struct tgroup *group, struct proc_data *buf) {
    char path[MAX_PATH];
    lock(&cg_lock);
    path_of(of(group), path, sizeof path);
    unlock(&cg_lock);
    proc_printf(buf, "0::%s\n", path[0] ? path : "/");
}

// --- files

// Finds the group a path is in, and which of its files it is. With parent: the
// group to make the last component in, whose name goes there.
static int find(const char *path, struct cgroup **cg, int *file, char *parent) {
    char name[MAX_NAME + 1]; int err = 0;
    *cg = &root; *file = DIR_;
    while (path_next_component(&path, name, &err)) {
        if (*file) return _ENOTDIR;
        struct cgroup *c = (*cg)->children;
        while (c && strcmp(c->name, name)) c = c->next;
        if (c) { *cg = c; if (parent && !*path) return _EEXIST; continue; }
        for (int i = 1; i < FILES; i++) if (!strcmp(name, names[i])) *file = i;
        if (*file) { if (parent) return _EEXIST; continue; }
        if (!parent || *path || strlen(name) >= sizeof root.name) return _ENOENT;
        strcpy(parent, name);
        return 0;
    }
    return err ? err : parent ? _EEXIST : 0;
}

static void fill(struct cgroup *cg, int file, struct statbuf *stat) {
    *stat = (struct statbuf) {.inode = cg->inode * 16 + file, .mode = file ? S_IFREG | (cg->mode & 0666) : cg->mode, .uid = cg->uid, .gid = cg->gid, .nlink = 1};
}
static void put(struct cgroup *cg) {
    if (--cg->refs || !cg->removed) return;
    struct cgroup *parent = cg->parent;
    free(cg);
    put(parent);
}

static struct fd *cg_open(struct mount *UNUSED(mount), const char *path, int UNUSED(flags), int UNUSED(mode)) {
    extern const struct fd_ops cgroup_fdops;
    struct cgroup *cg; int file;
    struct cgfile *f = calloc(1, sizeof *f);
    struct fd *fd = f ? fd_create(&cgroup_fdops) : NULL;
    if (!fd) { free(f); return ERR_PTR(_ENOMEM); }
    lock(&cg_lock);
    int err = find(path, &cg, &file, NULL);
    if (!err) {
        *f = (struct cgfile) {.cg = cg, .file = file, .fd = fd};
        cg->refs++;
        if (file == EVENTS) { f->next = watched; watched = f; }
        fd->fs_data = f;
    }
    unlock(&cg_lock);
    if (!err) return fd;
    free(f); fd->fs_data = NULL; fd_close(fd);
    return ERR_PTR(err);
}
static int cg_close(struct fd *fd) {
    struct cgfile *f = fd->fs_data;
    if (!f) return 0;
    lock(&cg_lock);
    if (f->file == EVENTS) for (struct cgfile **p = &watched; *p; p = &(*p)->next) if (*p == f) { *p = f->next; break; }
    put(f->cg);
    unlock(&cg_lock);
    free(f);
    return 0;
}

static ssize_t cg_pread(struct fd *fd, void *to, size_t size, off_t off) {
    struct cgfile *f = fd->fs_data;
    struct proc_data buf = {};
    if (!f->file) return _EISDIR;
    lock(&pids_lock); lock(&cg_lock);
    switch (f->file) {
        case PROCS: case THREADS: each(f->cg, false, list_one, &buf); break;
        case FREEZE: proc_printf(&buf, "%d\n", f->cg->frozen); break;
        case EVENTS:
            f->changed = false;
            proc_printf(&buf, "populated %d\nfrozen %d\n", each(f->cg, true, NULL, NULL) > 0, frozen(f->cg));
            break;
        case TYPE: proc_printf(&buf, "domain\n"); break;
    }
    unlock(&cg_lock); unlock(&pids_lock);
    size_t n = (size_t) off < buf.size ? buf.size - off : 0;
    if (n > size) n = size;
    if (n) memcpy(to, buf.data + off, n);
    free(buf.data);
    return n;
}

static ssize_t cg_pwrite(struct fd *fd, const void *from, size_t size, off_t UNUSED(off)) {
    struct cgfile *f = fd->fs_data;
    char text[32] = "";
    memcpy(text, from, size < sizeof text ? size : sizeof text - 1);
    const long value = strtol(text, NULL, 10);
    ssize_t res = size;
    lock(&pids_lock); lock(&cg_lock);
    switch (f->file) {
        case PROCS: case THREADS: {
            struct task *task = value ? pid_get_task(value) : current;
            if (!task || task->group->leader->zombie) { res = _ESRCH; break; }
            if (f->cg->removed) { res = _ENODEV; break; }
            struct cgroup *old = of(task->group);
            task->group->cgroup = f->cg;
            freeze_one(task->group->leader, NULL);
            changed(old); changed(f->cg);
            break;
        }
        case KILL: if (value == 1) each(f->cg, true, kill_one, NULL); else res = _EINVAL; break;
        case FREEZE:
            f->cg->frozen = value != 0;
            each(f->cg, true, freeze_one, NULL);
            changed(f->cg);
            break;
        case SUBTREE: break;
        default: res = _EINVAL;
    }
    unlock(&cg_lock); unlock(&pids_lock);
    return res;
}

static off_t_ cg_lseek(struct fd *fd, off_t_ off, int whence) {
    int err = generic_seek(fd, off, whence, 0);
    return err < 0 ? err : (off_t_) fd->offset;
}

static int cg_readdir(struct fd *fd, struct dir_entry *entry) {
    struct cgfile *f = fd->fs_data;
    if (f->file) return _ENOTDIR;
    unsigned long i = fd->offset;
    int res = 0;
    lock(&cg_lock);
    if (i < FILES - 1) {
        *entry = (struct dir_entry) {.inode = f->cg->inode * 16 + i + 1, .type = dirent_type_from_mode(S_IFREG)};
        strcpy(entry->name, names[i + 1]); res = 1;
    } else {
        struct cgroup *c = f->cg->children;
        for (i -= FILES - 1; c && i; i--) c = c->next;
        if (c) {
            *entry = (struct dir_entry) {.inode = c->inode * 16, .type = dirent_type_from_mode(S_IFDIR)};
            strcpy(entry->name, c->name); res = 1;
        }
    }
    unlock(&cg_lock);
    fd->offset += res;
    return res;
}

static int cg_poll(struct fd *fd) {
    struct cgfile *f = fd->fs_data;
    return POLL_READ | POLL_WRITE | (f->file == EVENTS && f->changed ? POLL_PRI | POLL_ERR : 0);
}

const struct fd_ops cgroup_fdops = {
    .pread = cg_pread, .pwrite = cg_pwrite, .lseek = cg_lseek, .readdir = cg_readdir, .poll = cg_poll, .close = cg_close,
};

// --- the file system

static int cg_stat(struct mount *UNUSED(mount), const char *path, struct statbuf *stat) {
    struct cgroup *cg; int file;
    lock(&cg_lock);
    int err = find(path, &cg, &file, NULL);
    if (!err) fill(cg, file, stat);
    unlock(&cg_lock);
    return err;
}
static int cg_fstat(struct fd *fd, struct statbuf *stat) {
    struct cgfile *f = fd->fs_data;
    lock(&cg_lock); fill(f->cg, f->file, stat); unlock(&cg_lock);
    return 0;
}
static int cg_mkdir(struct mount *UNUSED(mount), const char *path, mode_t_ mode) {
    struct cgroup *cg, *new = calloc(1, sizeof *new); int file;
    if (!new) return _ENOMEM;
    char name[MAX_NAME + 1];
    lock(&cg_lock);
    int err = find(path, &cg, &file, name);
    if (!err) {
        strcpy(new->name, name);
        new->parent = cg; cg->refs++; new->inode = next_inode++;
        new->mode = S_IFDIR | (mode & 07777); new->uid = current->euid; new->gid = current->egid;
        struct cgroup **p = &cg->children;
        while (*p) p = &(*p)->next;
        *p = new;
    }
    unlock(&cg_lock);
    if (err) free(new);
    return err;
}
static int cg_rmdir(struct mount *UNUSED(mount), const char *path) {
    struct cgroup *cg; int file;
    lock(&pids_lock); lock(&cg_lock);
    int err = find(path, &cg, &file, NULL);
    if (!err && file) err = _ENOTDIR;
    if (!err && (cg == &root || cg->children || each(cg, false, NULL, NULL))) err = _EBUSY;
    if (!err) {
        for (struct cgroup **p = &cg->parent->children; *p; p = &(*p)->next) if (*p == cg) { *p = cg->next; break; }
        cg->removed = true; cg->refs++; put(cg);
    }
    unlock(&cg_lock); unlock(&pids_lock);
    return err;
}
static int cg_change(struct cgroup *cg, struct attr attr) {
    switch (attr.type) {
        case attr_uid: cg->uid = attr.uid; break;
        case attr_gid: cg->gid = attr.gid; break;
        case attr_mode: cg->mode = S_IFDIR | (attr.mode & 07777); break;
        case attr_size: break;
    }
    return 0;
}
static int cg_setattr(struct mount *UNUSED(mount), const char *path, struct attr attr) {
    struct cgroup *cg; int file;
    lock(&cg_lock);
    int err = find(path, &cg, &file, NULL);
    if (!err && !file) cg_change(cg, attr);     // files have the owner of their group
    unlock(&cg_lock);
    return err;
}
static int cg_fsetattr(struct fd *fd, struct attr attr) {
    struct cgfile *f = fd->fs_data;
    lock(&cg_lock);
    if (!f->file) cg_change(f->cg, attr);
    unlock(&cg_lock);
    return 0;
}
static int cg_getpath(struct fd *fd, char *buf) {
    struct cgfile *f = fd->fs_data;
    lock(&cg_lock);
    path_of(f->cg, buf, MAX_PATH);
    if (f->file && strlen(buf) + 32 < MAX_PATH) { strcat(buf, "/"); strcat(buf, names[f->file]); }
    unlock(&cg_lock);
    return 0;
}

const struct fs_ops cgroupfs = {
    .name = "cgroup2", .magic = 0x63677270, .close = cg_close,
    .open = cg_open, .stat = cg_stat, .fstat = cg_fstat, .setattr = cg_setattr, .fsetattr = cg_fsetattr,
    .mkdir = cg_mkdir, .rmdir = cg_rmdir, .getpath = cg_getpath,
};
