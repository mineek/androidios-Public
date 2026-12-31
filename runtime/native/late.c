#include <sys/clonefile.h>
#include <TargetConditionals.h>
#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/loader.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "debug.h"
#include "fs/fd.h"
#include "native/late.h"
#include "native/native.h"
#include "native/native_mem.h"
#include "kernel/calls.h"
#include "kernel/mm.h"
#include "kernel/task.h"

#define ELFPACK_LIBRARY
#include "../../tools/elfpack/elfpack.c"

#define VERSION 4                          // change it when elfpack's output changes
#define KEEP_DAYS 60                       // for what is no longer used
#define KEEP_BYTES (6ull << 30)

static char dir[1024], status[256] = "off";
static _Atomic(late_signer) signer;
static _Atomic unsigned added;

const char *late_status(void) { return status; }

// ---- what is known about files -------------------------------------------------

struct known {
    struct known *next;
    dev_t dev; ino_t ino; off_t size; struct timespec mtime;
    const struct np_mod *mod;              // NULL: stays interpreted
};
static struct known *_Atomic table[4096];

static struct known *_Atomic *bucket(const struct stat *st) { return &table[(st->st_ino * 0x9e3779b97f4a7c15ull) >> 52]; }
static struct known *look_up(const struct stat *st) {
    for (struct known *k = *bucket(st); k; k = k->next)
        if (k->ino == st->st_ino && k->dev == st->st_dev && k->size == st->st_size &&
            k->mtime.tv_sec == st->st_mtimespec.tv_sec && k->mtime.tv_nsec == st->st_mtimespec.tv_nsec) return k;
    return NULL;
}
static void remember(const struct stat *st, const struct np_mod *mod) {
    struct known *k = malloc(sizeof *k);
    if (!k) return;
    *k = (struct known) {*bucket(st), st->st_dev, st->st_ino, st->st_size, st->st_mtimespec, mod};
    atomic_store(bucket(st), k);           // writers hold the lock; entries are never freed
}

static bool stat_file(struct fd *fd, struct stat *st) {
    return fd->ops->pread && fd->real_fd >= 0 && !fstat(fd->real_fd, st) && S_ISREG(st->st_mode);
}

const struct np_mod *late_find(struct fd *fd) {
    struct stat st;
    if (!signer || !stat_file(fd, &st)) return NULL;
    struct known *k = look_up(&st);
    return k ? k->mod : NULL;
}

void late_fix_headers(void *start, size_t size) {
    Elf64_Ehdr *eh = start;
    if (size < sizeof *eh || memcmp(eh->e_ident, ELFMAG, 4) || eh->e_ident[4] != ELFCLASS64 || eh->e_machine != EM_AARCH64 ||
        eh->e_phentsize != sizeof(Elf64_Phdr) || eh->e_phoff > size) return;
    for (size_t at = eh->e_phoff, i = 0; i < eh->e_phnum && at + sizeof(Elf64_Phdr) <= size; i++, at += sizeof(Elf64_Phdr)) {
        Elf64_Phdr ph;
        memcpy(&ph, (char *) start + at, sizeof ph);
        if (ph.p_type != PT_LOAD || ph.p_align <= NP_PAGE) continue;
        ph.p_align = NP_PAGE;
        memcpy((char *) start + at, &ph, sizeof ph);
    }
}

// ---- the Mach-O file -----------------------------------------------------------

#define ALIGN(n) (((n) + NP_PAGE - 1) & ~(uint64_t) (NP_PAGE - 1))

static bool write_all(int fd, const void *p, size_t n) {
    for (const char *c = p; n; ) {
        ssize_t w = write(fd, c, n < 1 << 30 ? n : 1 << 30);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        c += w; n -= w;
    }
    return true;
}

// A dylib with the pack and its index as sections; dyld never sees it.
static bool write_macho(const char *path, const struct buf *code, const struct buf *index, const uint8_t uuid[16]) {
    struct {
        struct mach_header_64 h;
        struct segment_command_64 text; struct section_64 guest, index;
        struct segment_command_64 link;
        struct dylib_command id; char name[16];
        struct symtab_command sym;
        struct dysymtab_command dysym;
        struct uuid_command uuid;
        struct build_version_command build;
    } m = {0};
    static const char zero[NP_PAGE];
    const uint64_t index_off = NP_PAGE + ALIGN(code->n), end = index_off + ALIGN(index->n);
    if (end > 0xf0000000u) { errno = EFBIG; return false; }
    m.h = (struct mach_header_64) {MH_MAGIC_64, CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, MH_DYLIB, 7,
        sizeof m - sizeof m.h, MH_NOUNDEFS | MH_DYLDLINK | MH_TWOLEVEL | MH_NO_REEXPORTED_DYLIBS, 0};
    m.text = (struct segment_command_64) {LC_SEGMENT_64, sizeof m.text + 2 * sizeof m.guest, SEG_TEXT, 0, end, 0, end,
        VM_PROT_READ | VM_PROT_EXECUTE, VM_PROT_READ | VM_PROT_EXECUTE, 2, 0};
    m.guest = (struct section_64) {"__guest", SEG_TEXT, NP_PAGE, code->n, NP_PAGE, 14, 0, 0, S_ATTR_PURE_INSTRUCTIONS};
    m.index = (struct section_64) {"__index", SEG_TEXT, index_off, index->n, index_off, 14};
    m.link = (struct segment_command_64) {LC_SEGMENT_64, sizeof m.link, SEG_LINKEDIT, end, NP_PAGE, end, 16, VM_PROT_READ, VM_PROT_READ};
    m.id = (struct dylib_command) {LC_ID_DYLIB, sizeof m.id + sizeof m.name, {{sizeof m.id}, 1, 1 << 16, 1 << 16}};
    strcpy(m.name, "guest.dylib");
    m.sym = (struct symtab_command) {LC_SYMTAB, sizeof m.sym, end, 0, end, 16};
    m.dysym = (struct dysymtab_command) {LC_DYSYMTAB, sizeof m.dysym};
    m.uuid = (struct uuid_command) {LC_UUID, sizeof m.uuid};
    memcpy(m.uuid.uuid, uuid, 16);
#if TARGET_OS_SIMULATOR
    const uint32_t platform = PLATFORM_IOSSIMULATOR;
#elif TARGET_OS_IPHONE
    const uint32_t platform = PLATFORM_IOS;
#else
    const uint32_t platform = PLATFORM_MACOS;
#endif
    m.build = (struct build_version_command) {LC_BUILD_VERSION, sizeof m.build, platform, 16 << 16, 16 << 16, 0};
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    bool ok = write_all(fd, &m, sizeof m) && write_all(fd, zero, NP_PAGE - sizeof m) &&
        write_all(fd, code->p, code->n) && write_all(fd, zero, ALIGN(code->n) - code->n) &&
        write_all(fd, index->p, index->n) && write_all(fd, zero, ALIGN(index->n) - index->n) && write_all(fd, zero, 16);
    int err = errno;
    close(fd);
    errno = err;
    return ok;
}

// ---- translating ---------------------------------------------------------------

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void forget(void) {
    struct buf *all[] = {&mods, &fixes, &sites, &plains, &pack};
    for (int i = 0; i < 5; i++) { free(all[i]->p); *all[i] = (struct buf) {0}; }
}
// The first half: elfpack's work. With fix, the headers get a segment for the stubs.
static bool translate(const char *name, uint8_t *file, size_t size, bool fix, const uint8_t id[20], char *error, size_t error_size) {
    mods.n = fixes.n = sites.n = plains.n = pack.n = 0; pack_no = 0;
    const char *why = do_image(name, file, size, fix, id);
    if (!why && !mods.n) why = "no code";
    if (why) { snprintf(error, error_size, "%s", why); return false; }
    return true;
}
// The second: a signed file of it.
static bool finish(const char *path, const uint8_t id[20], char *error, size_t error_size) {
    struct np_header h = {.magic = NP_MAGIC, .nmod = 1, .nfix = fixes.n / sizeof(struct np_fix), .nsite = sites.n / sizeof(struct np_site), .npack = 1};
    h.mod_off = sizeof h; h.fix_off = h.mod_off + mods.n; h.site_off = h.fix_off + fixes.n; h.plain_off = h.site_off + sites.n;
    struct buf index = {0};
    put(&index, &h, sizeof h); put(&index, mods.p, mods.n); put(&index, fixes.p, fixes.n); put(&index, sites.p, sites.n); put(&index, plains.p, plains.n);
    char tmp[1200]; snprintf(tmp, sizeof tmp, "%s.new", path);
    bool ok = write_macho(tmp, &pack, &index, id);
    if (!ok) snprintf(error, error_size, "%s: %s", tmp, strerror(errno));
    free(index.p);
    forget();
    if (ok) ok = signer(tmp, error, error_size);
    if (ok && rename(tmp, path) < 0) { snprintf(error, error_size, "%s: %s", path, strerror(errno)); ok = false; }
    if (!ok) unlink(tmp);
    return ok;
}
static bool make(const char *path, const char *name, uint8_t *file, size_t size, const uint8_t id[20], char *error, size_t error_size) {
    if (translate(name, file, size, false, id, error, error_size)) return finish(path, id, error, error_size);
    forget();
    return false;
}

// A file can shrink while we translate it. On APFS, privately map a
// temporary clone so clean input pages can be reclaimed even on cache hits.
// Callers serialize access with lock. Keep the extra readable zero padding.
struct snapshot { uint8_t *data; size_t mapped; };
static void drop_file(struct snapshot file) {
    if (file.mapped) munmap(file.data, file.mapped);
    else free(file.data);
}
static struct snapshot load_file(int fd, off_t size) {
    if (size < 0 || size > INT64_MAX - 4096) return (struct snapshot) {0};
    const size_t length = size + 4096;
    if (size >= (4 << 20)) {
        char tmp[1100];
        snprintf(tmp, sizeof tmp, "%s/.input", dir);
        unlink(tmp);
        if (!fclonefileat(fd, AT_FDCWD, tmp, 0)) {
            chmod(tmp, 0600);
            int copy = open(tmp, O_RDWR | O_CLOEXEC);
            unlink(tmp);
            if (copy >= 0) {
                struct stat st;
                void *p = MAP_FAILED;
                if (!fstat(copy, &st) && st.st_size == size && !ftruncate(copy, length))
                    p = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE, copy, 0);
                close(copy);
                if (p != MAP_FAILED) return (struct snapshot) {p, length};
            }
        }
    }
    uint8_t *file = calloc(1, length);
    off_t got = 0;
    while (file && got < size) {
        ssize_t n = pread(fd, file + got, size - got < 1 << 30 ? size - got : 1 << 30, got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { free(file); return (struct snapshot) {0}; }
        got += n;
    }
    return (struct snapshot) {file, 0};
}
static void name_of(const uint8_t *file, off_t size, uint8_t hash[CC_SHA256_DIGEST_LENGTH], char *path, size_t path_size, const char *suffix) {
    CC_SHA256_CTX c; CC_SHA256_Init(&c);
    for (off_t at = 0; at < size; at += 1 << 30) CC_SHA256_Update(&c, file + at, (CC_LONG) (size - at < 1 << 30 ? size - at : 1 << 30));
    CC_SHA256_Final(hash, &c);
    int n = snprintf(path, path_size, "%s/%d-", dir, VERSION);
    for (int i = 0; i < 20; i++) n += snprintf(path + n, path_size - n, "%02x", hash[i]);
    snprintf(path + n, path_size - n, "%s", suffix);
}

void late_prepare(struct fd *fd, bool executable) {
    struct stat st;
    Elf64_Ehdr eh;
    if (!signer || !native_available() || !stat_file(fd, &st) || look_up(&st)) return;
    if (pread(fd->real_fd, &eh, sizeof eh, 0) != sizeof eh || memcmp(eh.e_ident, ELFMAG, 4) || eh.e_ident[4] != ELFCLASS64 ||
        eh.e_machine != EM_AARCH64 || eh.e_type != ET_DYN) return;
    if (native_find(fd)) {
        pthread_mutex_lock(&lock);
        if (!look_up(&st)) remember(&st, NULL);   // the app has it: do not ask again
        pthread_mutex_unlock(&lock);
        return;
    }
    pthread_mutex_lock(&lock);
    if (look_up(&st)) { pthread_mutex_unlock(&lock); return; }
    struct timespec from, to;
    clock_gettime(CLOCK_MONOTONIC, &from);
    const struct np_mod *mod = NULL;
    char error[512] = "", name[1024] = "?";
    fcntl(fd->real_fd, F_GETPATH_NOFIRMLINK, name);
    const char *leaf = strrchr(name, '/'); leaf = leaf ? leaf + 1 : name;
    // artd reads the headers of every compiled package on an update. These
    // mappings never execute. Do not populate the translation cache or mark
    // the file as known before the app itself has requested it.
    const char *ext = strrchr(leaf, '.');
    if (!executable && ext && !strcmp(ext, ".odex") && current->mm->exefile) {
        char exe[1024];
        if (!fcntl(current->mm->exefile->real_fd, F_GETPATH_NOFIRMLINK, exe) &&
            strrchr(exe, '/') && !strcmp(strrchr(exe, '/'), "/artd")) {
            pthread_mutex_unlock(&lock);
            return;
        }
    }
    bool made = false;
    // A copy, since the file can change or shrink meanwhile; zeros follow it.
    struct snapshot input = load_file(fd->real_fd, st.st_size);
    uint8_t *file = input.data;
    if (file) {
        uint8_t hash[CC_SHA256_DIGEST_LENGTH];
        char path[1100]; name_of(file, st.st_size, hash, path, sizeof path, "");
        if (!access(path, F_OK)) {
            utimes(path, NULL);            // in use
            if (!(mod = native_add_late(path, error, sizeof error))) unlink(path);   // from another certificate, perhaps
        }
        if (!mod && (made = make(path, leaf, file, st.st_size, hash, error, sizeof error)))
            mod = native_add_late(path, error, sizeof error);
    } else snprintf(error, sizeof error, "could not read it");
    drop_file(input);
    remember(&st, mod);
    pthread_mutex_unlock(&lock);
    clock_gettime(CLOCK_MONOTONIC, &to);
    if (mod) snprintf(status, sizeof status, "%u more images", ++added);
    if (made || !mod) printk("LATE: %s: %s (%ld KB, %ld ms)\n", leaf, mod ? "translated" : error, (long) (st.st_size >> 10),
        (long) (to.tv_sec - from.tv_sec) * 1000 + (to.tv_nsec - from.tv_nsec) / 1000000);
}

// ---- libraries --------------------------------------------------------------

// Which files have a copy, by the file as it was; kept like `table`.
static struct copy {
    struct copy *next;
    struct known of;
    char *path;                            // NULL: it is fine as it is
} *_Atomic copies[1024];

static bool called_by_linker(void) {
    static const char name[] = "/linker64";
    char path[MAX_PATH] = "";
    struct mem *mem = current->mem;
    read_wrlock(&mem->lock);
    struct pt_entry *e = mem_pt(mem, PAGE(current->cpu.pc));
    if (e && e->data->fd) fd_mapping_identity_path(e->data->fd, path);
    read_wrunlock(&mem->lock);
    const size_t n = strlen(path);
    return n > sizeof name && !strcmp(path + n - (sizeof name - 1), name);
}

static bool save(const char *path, const struct buf *b) {
    char tmp[1200]; snprintf(tmp, sizeof tmp, "%s.new", path);
    const int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    const bool ok = out >= 0 && write_all(out, b->p, b->n);
    if (out >= 0) close(out);
    if (ok && !rename(tmp, path)) return true;
    unlink(tmp);
    return false;
}

// Our dex2oat leaves room itself.
static bool has_room(const struct buf *b) {
    if (!headers_ok(b->p, b->n)) return true;                      // not for us
    const Elf64_Ehdr *eh = (const void *) b->p;
    const Elf64_Phdr *ph = (const void *) (b->p + eh->e_phoff);
    for (int i = 0; i < eh->e_phnum; i++) if (ph[i].p_type == PT_LOAD && ph[i].p_paddr == NP_STUB_SEGMENT) return true;
    return false;
}

// A library that the app has code for, but from a system image that nobody prepared: a clone, with
// room behind it for the stubs.
static char *give_room(struct fd *fd, const struct stat *st, const struct np_mod *mod) {
    if (mod->stub_start == mod->stub_end) return NULL;
    char path[1100], tmp[1200];
    uint8_t hash[CC_SHA256_DIGEST_LENGTH];
    struct snapshot input = load_file(fd->real_fd, st->st_size);
    struct buf b = {.p = input.data, .n = st->st_size};
    if (!b.p) return NULL;
    if (has_room(&b)) { drop_file(input); return NULL; }
    name_of(b.p, b.n, hash, path, sizeof path, ".so");
    bool ok = !access(path, F_OK);
    if (ok) utimes(path, NULL);
    else {
        const Elf64_Ehdr *eh = (const void *) b.p;
        fix_headers((void *) (b.p + eh->e_phoff), eh->e_phnum, mod, 0);
        snprintf(tmp, sizeof tmp, "%s.new", path);
        unlink(tmp);
        if (!fclonefileat(fd->real_fd, AT_FDCWD, tmp, 0)) {
            chmod(tmp, 0644);
            const int out = open(tmp, O_WRONLY | O_CLOEXEC);
            const size_t n = eh->e_phnum * sizeof(Elf64_Phdr);
            ok = out >= 0 && pwrite(out, b.p + eh->e_phoff, n, eh->e_phoff) == (ssize_t) n;
            if (out >= 0) close(out);
            ok = ok && !rename(tmp, path);
            if (!ok) unlink(tmp);
        }
        ok = ok || save(path, &b);
    }
    drop_file(input);
    return ok ? strdup(path) : NULL;
}

// The path of a copy for the linker, or NULL.
static char *convert(struct fd *fd, const struct stat *st) {
    struct timespec from, to;
    clock_gettime(CLOCK_MONOTONIC, &from);
    char name[1024] = "?", path[1100], made[1100], error[512] = "";
    fcntl(fd->real_fd, F_GETPATH_NOFIRMLINK, name);
    const char *leaf = strrchr(name, '/'); leaf = leaf ? leaf + 1 : name;
    uint8_t hash[CC_SHA256_DIGEST_LENGTH];
    struct snapshot input = load_file(fd->real_fd, st->st_size);
    struct buf b = {.p = input.data, .n = st->st_size};
    if (!b.p) return NULL;
    if (has_room(&b)) { drop_file(input); return NULL; }
    name_of(b.p, b.n, hash, path, sizeof path, ".so");
    if (!access(path, F_OK)) { utimes(path, NULL); drop_file(input); return strdup(path); }
    const bool move = needs_moving(b.p, b.n);
    if (move) {
        struct buf new = {0};
        const char *why = move_image(b.p, b.n, &new);
        drop_file(input);
        if (why) { printk("LATE: %s: made for 4K pages, and %s\n", leaf, why); return NULL; }
        const size_t n = new.n;
        static const uint8_t zero[4096];
        put(&new, zero, sizeof zero);
        b = new; b.n = n; input = (struct snapshot) {b.p, 0};
    }
    const bool code = signer && native_available() && translate(leaf, b.p, b.n, true, hash, error, sizeof error);
    bool ok = (move || code) && save(path, &b);
    if (ok && code) {                      // what late_prepare() will look for
        name_of(b.p, b.n, hash, made, sizeof made, "");
        memcpy(((struct np_mod *) mods.p)->build_id, hash, 20);
        finish(made, hash, error, sizeof error);
    }
    forget();
    drop_file(input);
    clock_gettime(CLOCK_MONOTONIC, &to);
    printk("LATE: %s: %s%s (%ld KB, %ld ms)\n", leaf, move ? "moved to 16K pages, " : "", error[0] ? error : code ? "translated" : "not translated", (long) (st->st_size >> 10),
        (long) (to.tv_sec - from.tv_sec) * 1000 + (to.tv_nsec - from.tv_nsec) / 1000000);
    return ok ? strdup(path) : NULL;
}

// ---- libraries in APKs --------------------------------------------------------
//
// Most apps leave their libraries in the APK, from where the linker maps them. It is given
// a clone of that, with a copy of each library behind everything else, prepared like that of
// a file, and a new directory that points there. What was made of a library is found by the
// hash that the directory has with it.
#define HASH_ID 0x4c58                     // of an extra field
struct part { off_t start, size; uint8_t hash[20]; const struct np_mod *_Atomic mod; _Atomic bool tried; };
struct bundle { struct bundle *next; dev_t dev; ino_t ino; size_t n; struct part parts[]; };
static struct bundle *_Atomic bundles;     // entries are never freed

static uint32_t le16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | le16(p + 2) << 16; }
static void to16(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; }
static void to32(uint8_t *p, uint32_t v) { to16(p, v); to16(p + 2, v >> 16); }
static bool read_all(int fd, void *p, size_t n, off_t at) {
    for (char *c = p; n; ) {
        const ssize_t got = pread(fd, c, n < 1 << 30 ? n : 1 << 30, at);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return false;
        c += got; at += got; n -= got;
    }
    return true;
}

// The directory of a zip file, followed by its end record.
struct directory { uint8_t *p; size_t size; unsigned count; };
static struct directory read_directory(int fd, off_t size) {
    struct directory d = {0};
    uint8_t tail[22];
    // APKs have no comment as a rule. Do without the others.
    if (size < 22 || size > 0xffffffffll || !read_all(fd, tail, 22, size - 22) || le32(tail) != 0x06054b50) return d;
    const uint32_t n = le32(tail + 12), at = le32(tail + 16);
    if (!n || at == 0xffffffff || (off_t) at + n > size - 22 || !(d.p = malloc(n + 22))) return d;
    if (!read_all(fd, d.p, n, at)) { free(d.p); return (struct directory) {0}; }
    memcpy(d.p + n, tail, 22);
    d.size = n; d.count = le16(tail + 10);
    return d;
}
// Length of the entry at at, 0 if it is damaged.
static size_t entry_length(const struct directory *d, size_t at) {
    const uint8_t *e = d->p + at;
    if (at + 46 > d->size || le32(e) != 0x02014b50) return 0;
    const size_t n = 46 + le16(e + 28) + le16(e + 30) + le16(e + 32);
    return at + n <= d->size ? n : 0;
}
// Some have them elsewhere than in lib, but what is there for other processors is of no use.
static bool is_library(const uint8_t *e) {
    static const char lib[] = "lib/", ours[] = "lib/arm64-v8a/";
    const size_t n = le16(e + 28);
    const char *name = (const char *) e + 46;
    if (n < 4 || memcmp(name + n - 3, ".so", 3) || le16(e + 10) || le32(e + 20) != le32(e + 24)) return false;
    return memcmp(name, lib, 4) || (n > sizeof ours && !memcmp(name, ours, sizeof ours - 1));
}

static bool open_bundle(const char *path) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (fd < 0) return false;
    struct directory d = {0};
    if (!fstat(fd, &st)) d = read_directory(fd, st.st_size);
    close(fd);
    struct bundle *b = d.p ? calloc(1, sizeof *b + d.count * sizeof b->parts[0]) : NULL;
    size_t k = 0;
    for (size_t at = 0, n; b && k < d.count && (n = entry_length(&d, at)); at += n) {
        const uint8_t *e = d.p + at, *x = e + 46 + le16(e + 28);
        if (!is_library(e) || le16(e + 30) != 24 || le16(x) != HASH_ID || le16(x + 2) != 20) continue;
        b->parts[k].start = le32(e + 42) + 30 + le16(e + 28); b->parts[k].size = le32(e + 24);
        memcpy(b->parts[k++].hash, x + 4, 20);
    }
    free(d.p);
    if (!k) { free(b); return false; }
    b = realloc(b, sizeof *b + k * sizeof b->parts[0]) ?: b;     // most entries are something else
    b->dev = st.st_dev; b->ino = st.st_ino; b->n = k; b->next = bundles;
    atomic_store(&bundles, b);             // with the lock held
    return true;
}

// One library to behind the end of a clone. Moves *end; leaves it if this one stays as it is.
static void put_library(int out, uint8_t *e, off_t *end, struct buf *directory, const char *apk) {
    uint8_t head[30], hash[CC_SHA256_DIGEST_LENGTH];
    char error[512] = "", name[256], path[1100];
    const size_t name_len = le16(e + 28), size = le32(e + 24);
    size_t leaf = name_len;
    while (leaf && e[46 + leaf - 1] != '/') leaf--;
    snprintf(name, sizeof name, "%.*s", (int) (name_len - leaf), (char *) e + 46 + leaf);
    struct buf b = {0};
    if (read_all(out, head, 30, le32(e + 42)) && le32(head) == 0x04034b50 && (b.p = calloc(1, size + 4096)) &&
        read_all(out, b.p, size, (off_t) le32(e + 42) + 30 + le16(head + 26) + le16(head + 28)) && headers_ok(b.p, size)) {
        b.n = size;
        if (needs_moving(b.p, b.n)) {
            struct buf new = {0};
            const char *why = move_image(b.p, b.n, &new);
            free(b.p); b = (struct buf) {0};
            if (why) snprintf(error, sizeof error, "made for 4K pages, and %s", why);
            else { static const uint8_t zero[4096]; b.n = new.n; put(&new, zero, sizeof zero); b.p = new.p; }
        }
        // Only for the headers now, which say how much room there is. Not all are ever used.
        static const uint8_t none[20];
        if (b.n && !translate(name, b.p, b.n, true, none, error, sizeof error)) b.n = 0;
        forget();
    }
    const off_t data = ALIGN(*end + 30 + name_len);
    if (b.n && data + (off_t) b.n < 0xf0000000ll) {
        name_of(b.p, b.n, hash, path, sizeof path, "");
        uint8_t local[30] = {0}, extra[24];
        memcpy(local, e, 4); to32(local, 0x04034b50);
        memcpy(local + 4, e + 6, 6);       // version, flags, method
        to16(local + 6, le16(local + 6) & ~8u);                    // the sizes are here, not behind the data
        memcpy(local + 10, e + 12, 8);     // time, checksum: that of the original
        to32(local + 18, (uint32_t) b.n); to32(local + 22, (uint32_t) b.n);
        to16(local + 26, (uint32_t) name_len);
        if (pwrite(out, local, 30, data - 30 - name_len) == 30 && pwrite(out, e + 46, name_len, data - name_len) == (ssize_t) name_len &&
            pwrite(out, b.p, b.n, data) == (ssize_t) b.n) {
            uint8_t fixed[46]; memcpy(fixed, e, 46);
            to16(fixed + 8, le16(fixed + 8) & ~8u);
            to32(fixed + 20, (uint32_t) b.n); to32(fixed + 24, (uint32_t) b.n);
            to16(fixed + 30, 24); to16(fixed + 32, 0);
            to32(fixed + 42, (uint32_t) (data - 30 - name_len));
            to16(extra, HASH_ID); to16(extra + 2, 20); memcpy(extra + 4, hash, 20);
            put(directory, fixed, 46); put(directory, e + 46, name_len); put(directory, extra, 24);
            *end = data + b.n;
            free(b.p);
            return;
        }
    }
    if (error[0]) printk("LATE: %s in %s: %s\n", name, apk, error);
    free(b.p);
    put(directory, e, 46 + name_len + le16(e + 30) + le16(e + 32));
}

// The path of a clone for the linker, or NULL.
static char *convert_apk(struct fd *fd, const struct stat *st) {
    struct timespec from, to;
    clock_gettime(CLOCK_MONOTONIC, &from);
    if (!signer || !native_available()) return NULL;
    struct directory d = read_directory(fd->real_fd, st->st_size);
    if (!d.p) return NULL;
    char name[1024] = "?", path[1100], tmp[1200];
    fcntl(fd->real_fd, F_GETPATH_NOFIRMLINK, name);
    const char *leaf = strrchr(name, '/'); leaf = leaf ? leaf + 1 : name;
    uint8_t hash[CC_SHA256_DIGEST_LENGTH];
    name_of(d.p, d.size + 22, hash, path, sizeof path, ".apk");  // it has the checksums of everything
    bool ok = !access(path, F_OK);
    unsigned libraries = 0;
    if (ok) utimes(path, NULL);
    else {
        for (size_t at = 0, n; (n = entry_length(&d, at)); at += n) libraries += is_library(d.p + at);
        snprintf(tmp, sizeof tmp, "%s.new", path);
        unlink(tmp);
        if (libraries && !fclonefileat(fd->real_fd, AT_FDCWD, tmp, 0)) {
            chmod(tmp, 0644);
            const int out = open(tmp, O_RDWR | O_CLOEXEC);
            struct buf directory = {0};
            off_t end = st->st_size;
            for (size_t at = 0, n; out >= 0 && (n = entry_length(&d, at)); at += n) {
                if (is_library(d.p + at)) put_library(out, d.p + at, &end, &directory, leaf);
                else put(&directory, d.p + at, n);
            }
            uint8_t *tail = d.p + d.size;
            to32(tail + 12, (uint32_t) directory.n); to32(tail + 16, (uint32_t) end);
            put(&directory, tail, 22);
            ok = out >= 0 && end > st->st_size && pwrite(out, directory.p, directory.n, end) == (ssize_t) directory.n;
            if (out >= 0) close(out);
            free(directory.p);
            ok = ok && !rename(tmp, path);
            if (!ok) unlink(tmp);
        }
    }
    free(d.p);
    if (ok && !open_bundle(path)) { unlink(path); ok = false; }
    clock_gettime(CLOCK_MONOTONIC, &to);
    if (libraries) printk("LATE: %s: %s with %u libraries (%ld KB, %ld ms)\n", leaf, ok ? "cloned" : "could not be cloned", libraries, (long) (st->st_size >> 10),
        (long) (to.tv_sec - from.tv_sec) * 1000 + (to.tv_nsec - from.tv_nsec) / 1000000);
    return ok ? strdup(path) : NULL;
}

static struct part *find_part(struct fd *fd, off_t offset) {
    struct stat st;
    if (!fd->original || !atomic_load(&bundles) || !stat_file(fd, &st)) return NULL;
    for (struct bundle *b = bundles; b; b = b->next) {
        if (b->ino != st.st_ino || b->dev != st.st_dev) continue;
        for (size_t i = 0; i < b->n; i++)
            if (offset >= b->parts[i].start && offset < b->parts[i].start + b->parts[i].size) return &b->parts[i];
        break;
    }
    return NULL;
}

const struct np_mod *late_find_part(struct fd *fd, off_t offset, off_t *start) {
    struct part *p = find_part(fd, offset);
    if (!p) return NULL;
    *start = p->start;
    return p->mod;
}

void late_prepare_part(struct fd *fd, off_t offset) {
    struct part *p = find_part(fd, offset);
    if (!p || p->tried) return;
    pthread_mutex_lock(&lock);
    if (p->tried) { pthread_mutex_unlock(&lock); return; }
    struct timespec from, to;
    clock_gettime(CLOCK_MONOTONIC, &from);
    char path[1100], error[512] = "", name[1024] = "?";
    fcntl(fd->original - 1, F_GETPATH_NOFIRMLINK, name);
    const char *leaf = strrchr(name, '/'); leaf = leaf ? leaf + 1 : name;
    int n = snprintf(path, sizeof path, "%s/%d-", dir, VERSION);
    for (int i = 0; i < 20; i++) n += snprintf(path + n, sizeof path - n, "%02x", p->hash[i]);
    const struct np_mod *mod = NULL;
    bool made = false;
    if (!access(path, F_OK)) {
        utimes(path, NULL);
        if (!(mod = native_add_late(path, error, sizeof error))) unlink(path);
    }
    uint8_t *file = mod ? NULL : calloc(1, p->size + 4096);
    if (file && read_all(fd->real_fd, file, p->size, p->start) && (made = make(path, leaf, file, p->size, p->hash, error, sizeof error)))
        mod = native_add_late(path, error, sizeof error);
    free(file);
    atomic_store(&p->mod, mod);
    atomic_store(&p->tried, true);
    if (mod) snprintf(status, sizeof status, "%u more images", ++added);
    pthread_mutex_unlock(&lock);
    clock_gettime(CLOCK_MONOTONIC, &to);
    if (made || !mod) printk("LATE: library in %s: %s (%ld KB, %ld ms)\n", leaf, mod ? "translated" : error, (long) (p->size >> 10),
        (long) (to.tv_sec - from.tv_sec) * 1000 + (to.tv_nsec - from.tv_nsec) / 1000000);
}

void late_library(struct fd *fd) {
    struct stat st;
    Elf64_Ehdr eh;
    if (!dir[0] || !stat_file(fd, &st) || fd->original || fd->memfd || st.st_size < (off_t) sizeof eh) return;
    struct copy *_Atomic *list = &copies[(st.st_ino * 0x9e3779b97f4a7c15ull) >> 54];
    struct copy *c;
    #define FIND() for (c = *list; c; c = c->next) \
        if (c->of.ino == st.st_ino && c->of.dev == st.st_dev && c->of.size == st.st_size && \
            c->of.mtime.tv_sec == st.st_mtimespec.tv_sec && c->of.mtime.tv_nsec == st.st_mtimespec.tv_nsec) break
    FIND();
    if (!c) {
        if (pread(fd->real_fd, &eh, sizeof eh, 0) != sizeof eh) return;
        const bool apk = !memcmp(eh.e_ident, "PK\3\4", 4);
        if ((!apk && (memcmp(eh.e_ident, ELFMAG, 4) || eh.e_ident[4] != ELFCLASS64 ||
            eh.e_machine != EM_AARCH64 || eh.e_type != ET_DYN)) || !called_by_linker()) return;
        const struct np_mod *ours = apk ? NULL : native_find(fd);
        pthread_mutex_lock(&lock);
        FIND();
        if (!c && (c = calloc(1, sizeof *c))) {
            *c = (struct copy) {*list, {NULL, st.st_dev, st.st_ino, st.st_size, st.st_mtimespec, NULL}, apk ? convert_apk(fd, &st) : ours ? give_room(fd, &st, ours) : convert(fd, &st)};
            atomic_store(list, c);
        }
        pthread_mutex_unlock(&lock);
    }
    #undef FIND
    if (!c || !c->path || !called_by_linker()) return;
    const int copy = open(c->path, O_RDONLY | O_CLOEXEC);
    if (copy < 0) return;
    fd->original = fd->real_fd + 1;
    fd->real_fd = copy;
}

// An index for text without stubs.
static void put_plain_index(struct buf *index, uint32_t size) {
    struct np_mod mod = {.text_end = size, .stub_start = size, .stub_end = size, .image_end = size};
    struct np_header h = {.magic = NP_MAGIC, .nmod = 1, .npack = 1, .mod_off = sizeof h};
    h.fix_off = h.site_off = h.plain_off = sizeof h + sizeof mod;
    put(index, &h, sizeof h); put(index, &mod, sizeof mod);
}

static int64_t publish(uint64_t addr, uint64_t size) {
    static _Atomic unsigned serial;
    struct mem *mem = current->mem;
    if (!mem->nm || addr % NP_PAGE || size % NP_PAGE || !size || size > 64 << 20) return _EINVAL;
    if (!nmem_can_publish(mem, addr, size)) return _EFAULT;
    char path[1100], error[512] = "";
    const unsigned n = ++serial;
    snprintf(path, sizeof path, "%s/.code%u", dir, n);
    const struct buf code = {.p = (uint8_t *) addr, .n = size};
    struct buf index = {0};
    put_plain_index(&index, (uint32_t) size);
    uint8_t uuid[16] = {0}; memcpy(uuid, &n, sizeof n);
    const struct np_mod *mod = NULL;
    if (!write_macho(path, &code, &index, uuid)) snprintf(error, sizeof error, "%s: %s", path, strerror(errno));
    else if (signer(path, error, sizeof error)) mod = native_add_late(path, error, sizeof error);
    free(index.p);
    int err = _EPERM;
    if (mod) {
        write_wrlock(&mem->lock);
        err = nmem_publish(mem, mod, addr, size);
        write_wrunlock(&mem->lock);
        native_close_late(mod);
    }
    unlink(path);                          // not earlier: macOS may refuse to run a deleted file
    if (err < 0) printk("LATE: publishing %#llx+%#llx: %s (%d)\n", (unsigned long long) addr, (unsigned long long) size, error, err);
    return err;
}

int64_t late_code_call(uint64_t op, uint64_t a, uint64_t b) {
    switch (op) {
        case CODE_AVAILABLE: return signer && native_available() && current->mem->nm;
        case CODE_PUBLISH: return signer && native_available() ? publish(a, b) : _EPERM;
        case CODE_IS_NATIVE: return native_page_kind(a) == NATIVE_TEXT;
        case CODE_MAY_RUN: return !current->mem->nm || native_page_kind(a) == NATIVE_TEXT;
    }
    return _EINVAL;
}

bool late_test(char *error, size_t error_size) {
    struct buf code = {0}, index = {0};
    const uint32_t ret = 0xd65f03c0;
    for (unsigned i = 0; i < NP_PAGE / 4; i++) put(&code, &ret, 4);
    put_plain_index(&index, NP_PAGE);
    static const uint8_t uuid[16];
    char path[1100]; snprintf(path, sizeof path, "%s/.test", dir);
    unlink(path);
    bool ok = write_macho(path, &code, &index, uuid);
    if (!ok) snprintf(error, error_size, "%s: %s", path, strerror(errno));
    ok = ok && signer(path, error, error_size) && native_add_late(path, error, error_size);
    unlink(path);
    free(code.p); free(index.p);
    return ok;
}

struct kept { time_t used; off_t size; char name[64]; };
static int by_use(const void *a, const void *b) {
    const time_t x = ((const struct kept *) a)->used, y = ((const struct kept *) b)->used;
    return (y > x) - (y < x);
}
void late_init(const char *d, late_signer sign) {
    snprintf(dir, sizeof dir, "%s", d);
    mkdir(dir, 0755);
    DIR *all = opendir(dir);
    if (!all) { snprintf(status, sizeof status, "%s: %s", d, strerror(errno)); return; }
    const time_t now = time(NULL);
    struct kept *kept = NULL; size_t n = 0, cap = 0; uint64_t total = 0;
    for (struct dirent *e; (e = readdir(all)); ) {
        struct stat st;
        if (!strncmp(e->d_name, ".code", 5)) unlinkat(dirfd(all), e->d_name, 0);
        if (e->d_name[0] == '.' || fstatat(dirfd(all), e->d_name, &st, 0)) continue;
        if (now - st.st_mtimespec.tv_sec > KEEP_DAYS * 86400 || atoi(e->d_name) != VERSION || strstr(e->d_name, ".new")) { unlinkat(dirfd(all), e->d_name, 0); continue; }
        if (n == cap) {
            struct kept *more = realloc(kept, (cap = cap ? cap * 2 : 256) * sizeof *kept);
            if (!more) break;
            kept = more;
        }
        kept[n].used = st.st_mtimespec.tv_sec; kept[n].size = st.st_size;
        snprintf(kept[n++].name, sizeof kept->name, "%s", e->d_name);
    }
    // Apps that are updated leave their old code behind. What was used last stays.
    if (n) qsort(kept, n, sizeof *kept, by_use);
    for (size_t i = 0; i < n; i++) if ((total += kept[i].size) > KEEP_BYTES) unlinkat(dirfd(all), kept[i].name, 0);
    free(kept);
    closedir(all);
    snprintf(status, sizeof status, "ready");
    signer = sign;
}
