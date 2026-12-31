#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <limits.h>
#include <regex.h>
#include <removefile.h>
#include <sqlite3.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/clonefile.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#include "fs/fake-db.h"
#include "platform/guest_file_caps.h"
#include "Gsi.h"

// libarchive is part of iOS, its header is not.
struct archive; struct archive_entry;
struct archive *archive_read_new(void);
int archive_read_support_filter_all(struct archive *), archive_read_support_format_zip(struct archive *), archive_read_support_format_7zip(struct archive *),
    archive_read_support_format_raw(struct archive *), archive_read_open_filename(struct archive *, const char *, size_t), archive_read_open_memory(struct archive *, const void *, size_t),
    archive_read_next_header(struct archive *, struct archive_entry **), archive_read_free(struct archive *);
ssize_t archive_read_data(struct archive *, void *, size_t);
const char *archive_error_string(struct archive *), *archive_entry_pathname(struct archive_entry *);
int64_t archive_entry_size(struct archive_entry *), archive_filter_bytes(struct archive *, int);

static _Thread_local char *why; static _Thread_local unsigned why_size;
__attribute__((format(printf, 1, 2))) static bool fail(const char *f, ...) {
    va_list a; va_start(a, f);
    if (!*why) vsnprintf(why, why_size, f, a);         // the first is the cause
    va_end(a);
    return false;
}
static bool fail_errno(const char *what) { return fail(errno == ENOSPC ? "There is not enough free space." : "%s: %s", what, strerror(errno)); }

// ---- sources: files, and files inside of them ------------------------------

struct src { bool (*read)(struct src *, void *, size_t, uint64_t); uint64_t size; };
static bool get(struct src *s, void *to, size_t n, uint64_t at) {
    return at > s->size || n > s->size - at ? fail("The image is damaged or not complete.") : s->read(s, to, n, at);
}

struct file_src { struct src s; int fd; };
static bool file_read(struct src *s, void *to, size_t n, uint64_t at) {
    for (char *p = to; n; ) {
        const ssize_t r = pread(((struct file_src *) s)->fd, p, n, at);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return r ? fail_errno("Reading") : fail("The image is not complete.");
        p += r; n -= r; at += r;
    }
    return true;
}
static struct file_src file_src(int fd) {
    struct stat st = {0}; fstat(fd, &st);
    return (struct file_src) {{file_read, st.st_size}, fd};
}

struct part_src { struct src s, *of; uint64_t at; };
static bool part_read(struct src *s, void *to, size_t n, uint64_t at) { struct part_src *p = (void *) s; return get(p->of, to, n, p->at + at); }
static struct part_src part_src(struct src *of, uint64_t at, uint64_t size) { return (struct part_src) {{part_read, size}, of, at}; }

// Android's sparse images: pieces that are there, or are filled with four bytes, or are empty.
struct sparse_src { struct src s, *of; struct piece { uint64_t start, end, at; uint32_t fill; bool here; } *p; unsigned n; };
static bool sparse_read(struct src *s, void *to, size_t n, uint64_t at) {
    struct sparse_src *x = (void *) s;
    for (uint8_t *out = to; n; ) {
        unsigned lo = 0, hi = x->n;
        while (lo + 1 < hi) { const unsigned m = (lo + hi) / 2; if (x->p[m].start <= at) lo = m; else hi = m; }
        const struct piece *p = &x->p[lo];
        if (at < p->start || at >= p->end) return fail("The image is damaged.");
        const size_t now = n < p->end - at ? n : p->end - at;
        if (p->here) { if (!get(x->of, out, now, p->at + (at - p->start))) return false; }
        else for (size_t i = 0; i < now; i++) out[i] = p->fill >> (at + i) % 4 * 8;
        out += now; n -= now; at += now;
    }
    return true;
}
static bool sparse_open(struct sparse_src *x, struct src *of) {
    struct { uint32_t magic; uint16_t major, minor, header, chunk; uint32_t block, blocks, chunks, crc; } h;
    struct { uint16_t type, unused; uint32_t blocks, bytes; } c;
    if (!get(of, &h, sizeof h, 0)) return false;
    if (h.header < sizeof h || h.chunk < sizeof c || h.chunks > 1 << 22 || !h.block || !(x->p = calloc(h.chunks + 1, sizeof *x->p))) return fail("The image is damaged.");
    x->of = of; x->s = (struct src) {sparse_read, (uint64_t) h.block * h.blocks};
    uint64_t at = h.header, to = 0;
    for (uint32_t i = 0; i < h.chunks; i++, at += c.bytes) {
        if (!get(of, &c, sizeof c, at)) return false;
        if (c.bytes < h.chunk) return fail("The image is damaged.");
        const uint64_t size = (uint64_t) c.blocks * h.block;
        if (c.type == 0xcac4) continue;                                                // a checksum
        if (c.type < 0xcac1 || c.type > 0xcac3) return fail("The image is damaged.");
        struct piece *p = &x->p[x->n++];
        *p = (struct piece) {to, to + size, at + h.chunk, 0, c.type == 0xcac1};
        to += size;
        if (c.type == 0xcac2 && !get(of, &p->fill, 4, at + h.chunk)) return false;
    }
    return true;
}

static int temporary(const char *dir) {
    char path[1100]; snprintf(path, sizeof path, "%s/gsi.XXXXXX", dir);
    const int fd = mkstemp(path);
    if (fd >= 0) unlink(path); else fail_errno("Creating a temporary file");
    return fd;
}
static bool put(int fd, const void *from, size_t n) {
    for (const char *p = from; n; ) {
        const ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return fail_errno("Writing"); }
        p += w; n -= w;
    }
    return true;
}

// ---- ext4 ------------------------------------------------------------------

struct ext4 { struct src *of; uint32_t block, inode_size, per_group, inodes, first; bool large; uint8_t *groups; uint32_t group_size, ngroups; };
struct inode { uint8_t raw[1024]; uint32_t number, mode, uid, gid, flags, mtime; uint64_t size; };
static uint32_t u16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t u32(const uint8_t *p) { return u16(p) | u16(p + 2) << 16; }
static uint64_t u64(const uint8_t *p) { return u32(p) | (uint64_t) u32(p + 4) << 32; }

static bool ext4_open(struct ext4 *f, struct src *of) {
    uint8_t s[1024];
    if (!get(of, s, sizeof s, 1024)) return false;
    if (u16(s + 0x38) != 0xef53)
        return u32(s) == 0xe0f5e1e2 ? fail("This image has the EROFS format, which cannot be read yet. Choose the EXT4 version of it.") : fail("This is not a system image.");
    *f = (struct ext4) {.of = of, .block = 1024u << (u32(s + 0x18) & 15), .inode_size = u16(s + 0x58), .per_group = u32(s + 0x28), .inodes = u32(s), .first = u32(s + 0x14)};
    f->large = u32(s + 0x60) & 0x80;
    f->group_size = f->large ? u16(s + 0xfe) : 32;
    if (f->block > 65536 || f->inode_size < 128 || f->inode_size > 1024 || !f->per_group || f->group_size < 32 || f->group_size > 1024) return fail("The image is damaged.");
    f->ngroups = (f->inodes + f->per_group - 1) / f->per_group;
    if (f->ngroups > 1 << 20 || !(f->groups = malloc((size_t) f->ngroups * f->group_size))) return fail("The image is damaged.");
    return get(of, f->groups, (size_t) f->ngroups * f->group_size, (uint64_t) (f->first + 1) * f->block);
}
static bool ext4_inode(struct ext4 *f, uint32_t number, struct inode *i) {
    if (!number || number > f->inodes) return fail("The image is damaged.");
    const uint8_t *g = f->groups + (size_t) ((number - 1) / f->per_group) * f->group_size;
    const uint64_t table = u32(g + 8) | (f->large && f->group_size >= 64 ? (uint64_t) u32(g + 0x28) << 32 : 0);
    memset(i, 0, sizeof *i);
    if (!get(f->of, i->raw, f->inode_size, table * f->block + (uint64_t) ((number - 1) % f->per_group) * f->inode_size)) return false;
    const uint8_t *r = i->raw;
    i->number = number; i->mode = u16(r); i->uid = u16(r + 2) | u16(r + 0x78) << 16; i->gid = u16(r + 0x18) | u16(r + 0x7a) << 16;
    i->size = u32(r + 4) | (uint64_t) u32(r + 0x6c) << 32; i->flags = u32(r + 0x20); i->mtime = u32(r + 0x10);
    return true;
}

struct run { uint32_t block, n; uint64_t at; };        // at 0: nothing there, so zeros
struct ext4_file { struct src s; struct ext4 *f; struct run *runs; unsigned n, room; };
static bool ext4_extents(struct ext4_file *x, const uint8_t *node, size_t size, int depth) {
    const unsigned n = u16(node + 2), level = u16(node + 6);
    if (u16(node) != 0xf30a || 12 + (size_t) n * 12 > size || depth > 5) return fail("The image is damaged.");
    for (unsigned i = 0; i < n; i++) {
        const uint8_t *e = node + 12 + i * 12;
        if (level) {
            uint8_t *next = malloc(x->f->block);
            const bool ok = next && get(x->f->of, next, x->f->block, (u32(e + 4) | (uint64_t) u16(e + 8) << 32) * x->f->block) && ext4_extents(x, next, x->f->block, depth + 1);
            free(next);
            if (!ok) return fail("The image is damaged.");
            continue;
        }
        const uint32_t len = u16(e + 4);
        if (x->n == x->room && !(x->runs = reallocf(x->runs, (x->room = x->room * 2 + 8) * sizeof *x->runs))) return fail("Out of memory.");
        x->runs[x->n++] = (struct run) {u32(e), len > 32768 ? len - 32768 : len, len > 32768 ? 0 : u32(e + 8) | (uint64_t) u16(e + 6) << 32};
    }
    return true;
}
static bool ext4_read(struct src *s, void *to, size_t n, uint64_t at) {
    struct ext4_file *x = (void *) s;
    const uint32_t size = x->f->block;
    for (uint8_t *out = to; n; ) {
        const uint64_t block = at / size;
        unsigned lo = 0, hi = x->n;                        // the first run that ends behind it
        while (lo < hi) { const unsigned m = (lo + hi) / 2; if ((uint64_t) x->runs[m].block + x->runs[m].n <= block) lo = m + 1; else hi = m; }
        const struct run *r = lo < x->n ? &x->runs[lo] : NULL;
        const bool inside = r && r->block <= block;
        const uint64_t end = inside ? ((uint64_t) r->block + r->n) * size : r ? (uint64_t) r->block * size : at + n;
        const size_t now = n < end - at ? n : end - at;
        if (inside && r->at) { if (!get(x->f->of, out, now, (r->at + (block - r->block)) * size + at % size)) return false; }
        else memset(out, 0, now);
        out += now; n -= now; at += now;
    }
    return true;
}
static bool ext4_file(struct ext4_file *x, struct ext4 *f, const struct inode *i) {
    *x = (struct ext4_file) {{ext4_read, i->size}, f};
    if (!i->size) return true;
    if (!(i->flags & 0x80000)) return fail("The image has files of a kind that cannot be read.");
    return ext4_extents(x, i->raw + 0x28, 60, 0);
}
static bool ext4_link(struct ext4 *f, const struct inode *i, char *to, size_t room) {
    if (i->size >= room) return fail("The image is damaged.");
    to[i->size] = 0;
    if (i->size < 60 && !(i->flags & 0x80000)) { memcpy(to, i->raw + 0x28, i->size); return true; }
    struct ext4_file x;
    const bool ok = ext4_file(&x, f, i) && get(&x.s, to, i->size, 0);
    free(x.runs);
    return ok;
}
// What a program may do without being root is the only extended attribute that is used.
static size_t ext4_caps_in(const uint8_t *names, const uint8_t *values, const uint8_t *end, uint8_t *caps) {
    for (const uint8_t *e = names; e + 16 <= end && u32(e); e += (16 + e[0] + 3) & ~3) {
        const uint32_t size = u32(e + 8);
        if (e[1] == 6 && e[0] == 10 && e + 26 <= end && !memcmp(e + 16, "capability", 10) && size <= LR_GUEST_CAPS_MAX && u16(e + 2) + size <= (size_t) (end - values)) {
            memcpy(caps, values + u16(e + 2), size);
            return size;
        }
    }
    return 0;
}
static size_t ext4_caps(struct ext4 *f, const struct inode *i, uint8_t *caps) {
    size_t n = 0;
    const unsigned extra = f->inode_size > 128 ? 128 + u16(i->raw + 0x80) : 0;
    if (extra && extra + 4 < f->inode_size && u32(i->raw + extra) == 0xea020000)
        n = ext4_caps_in(i->raw + extra + 4, i->raw + extra + 4, i->raw + f->inode_size, caps);
    const uint64_t at = u32(i->raw + 0x68) | (uint64_t) u16(i->raw + 0x76) << 32;
    uint8_t *b = !n && at ? malloc(f->block) : NULL;
    if (b && get(f->of, b, f->block, at * f->block) && u32(b) == 0xea020000) n = ext4_caps_in(b + 32, b, b + f->block, caps);
    free(b);
    return n;
}

// ---- the system that is made -----------------------------------------------
// The file system of the runtime: files in data/, and who owns them in meta.db.

struct out {
    int root;
    bool oneui;
    sqlite3 *db;
    sqlite3_stmt *add_stat, *add_path, *find, *drop, *drop_stat;
    void (*progress)(double); double total, done;
};
#define SQL(o, text) (sqlite3_exec((o)->db, text, NULL, NULL, NULL) == SQLITE_OK || fail("The database: %s", sqlite3_errmsg((o)->db)))
static bool out_open(struct out *o, const char *dir, bool new) {
    char path[1100];
    if (new && mkdir(dir, 0755)) return fail_errno("Creating the system folder");
    snprintf(path, sizeof path, "%s/data", dir);
    if (new && mkdir(path, 0755)) return fail_errno("Creating the system folder");
    if ((o->root = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) return fail_errno("Opening the system folder");
    if (!new) o->oneui = faccessat(o->root, "vendor/etc/vintf/manifest/ios-samsung.xml", F_OK, 0) == 0;
    snprintf(path, sizeof path, "%s/meta.db", dir);
    if (sqlite3_open(path, &o->db) != SQLITE_OK) return fail("The database could not be opened.");
    if (new && !SQL(o, "create table meta (id integer unique default 0, db_inode integer); insert into meta (db_inode) values (0);"
            "create table stats (inode integer primary key, stat blob); create table paths (path blob primary key, inode integer references stats(inode));"
            "create index inode_to_path on paths (inode, path); pragma user_version=3;")) return false;
    #define PREPARED(s, text) (sqlite3_prepare_v2(o->db, text, -1, &o->s, NULL) == SQLITE_OK)
    if (!PREPARED(add_stat, "insert into stats (stat) values (?)") || !PREPARED(add_path, "insert or replace into paths values (?, ?)") ||
        !PREPARED(find, "select inode, stat from paths join stats using (inode) where path = ?") || !PREPARED(drop, "delete from paths where path = ?") ||
        !PREPARED(drop_stat, "delete from stats where inode = ?1 and not exists (select 1 from paths where inode = ?1)"))
        return fail("The database: %s", sqlite3_errmsg(o->db));
    return SQL(o, "begin");
}
static bool out_close(struct out *o, bool ok, const char *dir) {
    if (o->db) {
        sqlite3_finalize(o->add_stat); sqlite3_finalize(o->add_path); sqlite3_finalize(o->find); sqlite3_finalize(o->drop); sqlite3_finalize(o->drop_stat);
        struct stat st; char path[1100]; snprintf(path, sizeof path, "%s/meta.db", dir);
        // It remembers the inode of its own file, to notice copies.
        if (ok && !stat(path, &st)) { char text[100]; snprintf(text, sizeof text, "update meta set db_inode = %llu", (unsigned long long) st.st_ino); ok = SQL(o, text); }
        if (ok) ok = SQL(o, "commit");
        sqlite3_close(o->db);
    }
    if (o->root >= 0) close(o->root);
    return ok;
}
static bool describe(struct out *o, const char *path, const struct ish_stat *st) {
    sqlite3_bind_blob(o->add_stat, 1, st, sizeof *st, SQLITE_TRANSIENT);
    bool ok = sqlite3_step(o->add_stat) == SQLITE_DONE; sqlite3_reset(o->add_stat);
    sqlite3_bind_blob(o->add_path, 1, path, (int) strlen(path), SQLITE_TRANSIENT);
    sqlite3_bind_int64(o->add_path, 2, sqlite3_last_insert_rowid(o->db));
    ok = ok && sqlite3_step(o->add_path) == SQLITE_DONE; sqlite3_reset(o->add_path);
    return ok || fail("The database: %s", sqlite3_errmsg(o->db));
}
static bool described(struct out *o, const char *path, struct ish_stat *st) {
    sqlite3_bind_blob(o->find, 1, path, (int) strlen(path), SQLITE_TRANSIENT);
    const bool found = sqlite3_step(o->find) == SQLITE_ROW && sqlite3_column_bytes(o->find, 1) == sizeof *st;
    if (found && st) memcpy(st, sqlite3_column_blob(o->find, 1), sizeof *st);
    sqlite3_reset(o->find);
    return found;
}
static bool host_path(struct out *o, const char *path, char *to, size_t room) {
    if (fcntl(o->root, F_GETPATH, to) < 0) return false;
    strlcat(to, path, room);
    return true;
}
static void forget(struct out *o, const char *path) {
    int64_t inode = -1;
    sqlite3_bind_blob(o->find, 1, path, (int) strlen(path), SQLITE_TRANSIENT);
    if (sqlite3_step(o->find) == SQLITE_ROW) inode = sqlite3_column_int64(o->find, 0);
    sqlite3_reset(o->find);
    if (inode < 0) return;
    sqlite3_bind_blob(o->drop, 1, path, (int) strlen(path), SQLITE_TRANSIENT); sqlite3_step(o->drop); sqlite3_reset(o->drop);
    sqlite3_bind_int64(o->drop_stat, 1, inode); sqlite3_step(o->drop_stat); sqlite3_reset(o->drop_stat);
}
// A file, or a directory and all that is in it.
static bool out_remove(struct out *o, const char *path) {
    char host[PATH_MAX];
    forget(o, path);
    sqlite3_stmt *in = NULL;
    // Paths are stored without an ending zero; '0' follows '/'.
    sqlite3_prepare_v2(o->db, "select path from paths where path >= cast(?1 || '/' as blob) and path < cast(?1 || '0' as blob)", -1, &in, NULL);
    sqlite3_bind_text(in, 1, path, -1, SQLITE_TRANSIENT);
    char **all = NULL; size_t n = 0;
    while (sqlite3_step(in) == SQLITE_ROW) {
        if (n % 1024 == 0 && !(all = reallocf(all, (n + 1024) * sizeof *all))) break;
        all[n++] = strndup(sqlite3_column_blob(in, 0), sqlite3_column_bytes(in, 0));
    }
    sqlite3_finalize(in);
    for (size_t i = 0; i < n; i++) { forget(o, all[i]); free(all[i]); }
    free(all);
    if (!host_path(o, path, host, sizeof host)) return fail_errno("Removing a file");
    return !removefile(host, NULL, REMOVEFILE_RECURSIVE) || errno == ENOENT || fail_errno("Removing a file");
}
static bool out_dir(struct out *o, const char *path, uint32_t mode, uint32_t uid, uint32_t gid) {
    if (*path && mkdirat(o->root, path + 1, 0755) && errno != EEXIST) return fail_errno(path);
    return describe(o, path, &(struct ish_stat) {S_IFDIR | (mode & 07777), uid, gid, 0});
}
static int out_file(struct out *o, const char *path, uint32_t mode, uint32_t uid, uint32_t gid) {
    unlinkat(o->root, path + 1, 0);
    const int fd = openat(o->root, path + 1, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) { fail_errno(path); return -1; }
    if (!describe(o, path, &(struct ish_stat) {mode, uid, gid, 0})) { close(fd); return -1; }
    return fd;
}
static bool out_text(struct out *o, const char *path, uint32_t mode, const void *text, size_t n) {
    const int fd = out_file(o, path, mode, 0, 0);
    const bool ok = fd >= 0 && put(fd, text, n);
    if (fd >= 0) close(fd);
    return ok;
}
// Changes the contents of a file that is there; its owner stays.
static char *in_text(struct out *o, const char *path, size_t *size) {
    const int fd = openat(o->root, path + 1, O_RDONLY | O_CLOEXEC);
    struct stat st; char *s = NULL;
    if (fd >= 0 && !fstat(fd, &st) && (s = malloc(st.st_size + 1))) { const ssize_t n = read(fd, s, st.st_size); s[n < 0 ? 0 : n] = 0; if (size) *size = n < 0 ? 0 : n; }
    if (fd >= 0) close(fd);
    return s;
}
static bool replace(struct out *o, const char *path, const void *text, size_t n) {
    const int fd = openat(o->root, path + 1, O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT || fail_errno(path);
    const bool ok = put(fd, text, n);
    close(fd);
    return ok;
}

// ---- taking the files out ----------------------------------------------------

static bool ends(const char *s, const char *with) { const size_t n = strlen(s), m = strlen(with); return n >= m && !strcmp(s + n - m, with); }
static bool under(const char *path, const char *dir) { const size_t n = strlen(dir); return !strncmp(path, dir, n) && (!path[n] || path[n] == '/'); }
static const char *base(const char *path) { const char *s = strrchr(path, '/'); return s ? s + 1 : path; }

// 32-bit code cannot run on iOS devices, code compiled for another ART is of no use, and the APEXes
// get flattened. Chromium cannot run here: image/webview is in its place. Generic images also come with
// settings for each of hundreds of phones, and an app to choose workarounds for their vendor partitions.
static bool skip_system(const char *p) {
    static const char *const no[] = {"/lost+found", "/system/apex", "/system/lib", "/system/bin/linker", "/system/bin/app_process32", "/system/framework/arm", "/system/framework/arm64",
        "/system/product/app/webview", "/system/product/app/WebViewGoogle", "/system/product/app/WebViewGoogle64", "/system/product/app/TrichromeLibrary", "/system/product/app/TrichromeLibrary64", "/system/priv-app/TrebleApp",
        "/system/system_ext/priv-app/AudioFX"};    // needs audio effects, and crashes without
    for (unsigned i = 0; i < sizeof no / sizeof *no; i++) if (under(p, no[i])) return true;
    if (under(p, "/system/product/apex") && ends(p, ".apex.ext4")) return true;
    if (!strncmp(base(p), "treble-overlay-", 15)) return true;
    return !strcmp(base(p), "oat") || ends(p, ".fsv_meta") || ends(p, ".odex") || (under(p, "/system/framework") && ends(p, ".vdex"));
}
static const char *rest_of(const char *p) { p = strchr(p + strlen("/apex/"), '/'); return p ? p : ""; }
// One UI keeps these running all the time for a modem, a Qualcomm chip and sensors that are
// not here, or to send diagnostics. All of Android has to do with the threads of one app.
static bool skip_oneui(const char *p) {
    static const char *const no[] = {"/system/priv-app/imsservice", "/system/priv-app/ImsLogger", "/system/app/ImsSettings", "/system/app/sveservice",
        "/system/system_ext/app/QCC", "/system/system_ext/priv-app/com.qualcomm.location", "/system/system_ext/priv-app/com.qualcomm.qti.services.systemhelper",
        "/system/priv-app/DiagMonAgent97", "/system/priv-app/SamsungDeviceHealthManagerService", "/system/priv-app/knoxanalyticsagent"};
    for (unsigned i = 0; i < sizeof no / sizeof *no; i++) if (under(p, no[i])) return true;
    return !strcmp(p, "/system/lib64/libPSI.so");              // Samsung's video library is supplied separately in system_ext
}
static bool skip_apex(const char *p) { const char *r = rest_of(p); return under(r, "/lib") || under(r, "/lost+found"); }
// Of virtual machines, the framework needs only the Java side.
static bool skip_virt(const char *p) {
    const char *r = rest_of(p);
    static const char *const no[] = {"/bin", "/lib64", "/etc/fs", "/app", "/priv-app"};
    for (unsigned i = 0; i < 5; i++) if (under(r, no[i])) return true;
    return skip_apex(p) || (under(r, "/etc") && (ends(r, ".img") || ends(r, ".bin") || strstr(r, "/microdroid") || strstr(r, "/init")));
}

// The contents of a directory. top: where the file system goes in the tree.
static bool extract(struct out *o, struct ext4 *f, uint32_t number, const char *path, bool (*skip)(const char *), int depth) {
    struct inode *i = malloc(sizeof *i);
    struct ext4_file dir = {0};
    uint8_t *names = NULL, *buffer = NULL;
    bool ok = i && depth < 60 && ext4_inode(f, number, i) && ext4_file(&dir, f, i);
    if (ok && ((i->mode & S_IFMT) != S_IFDIR || i->size > 64 << 20)) ok = fail("The image is damaged.");
    ok = ok && out_dir(o, path, i->mode, i->uid, i->gid) && (names = malloc(i->size + 1)) && get(&dir.s, names, i->size, 0);
    const size_t size = ok ? i->size : 0;
    for (size_t at = 0; ok && at + 8 <= size; ) {
        const uint8_t *e = names + at;
        const uint32_t child = u32(e), step = u16(e + 4), n = e[6];
        if (step < 8 || n + 8 > step || at + step > size) { ok = fail("The image is damaged."); break; }
        at += step;
        if (!child || (n == 1 && e[8] == '.') || (n == 2 && e[8] == '.' && e[9] == '.')) continue;
        char name[PATH_MAX];
        if (memchr(e + 8, '/', n) || memchr(e + 8, 0, n) || snprintf(name, sizeof name, "%s/%.*s", path, (int) n, e + 8) >= 1024) { ok = fail("The image is damaged."); break; }
        if (skip && skip(name)) continue;
        // APFS normally folds case. If "Permissions" is created first,
        // F_GETPATH reports that name even for "permissions", hiding every
        // framework permission and shared library from fakefs readdir.
        if (o->oneui) {
            if (!strcmp(name, "/system/etc/Permissions")) strcpy(name, "/system/etc/Permissions.samsung");
            if (skip_oneui(name)) continue;
        }
        if (!(ok = ext4_inode(f, child, i))) break;
        const uint32_t kind = i->mode & S_IFMT;
        if (kind == S_IFDIR) { ok = extract(o, f, child, name, skip, depth + 1); continue; }
        if (kind == S_IFLNK) { char to[4096]; ok = ext4_link(f, i, to, sizeof to) && out_text(o, name, i->mode, to, i->size); continue; }
        if (kind != S_IFREG) continue;
        struct ext4_file x = {0};
        const int fd = out_file(o, name, i->mode, i->uid, i->gid);
        ok = fd >= 0 && ext4_file(&x, f, i) && (buffer || (buffer = malloc(1 << 20)));
        for (uint64_t done = 0; ok && done < i->size; ) {
            const size_t now = i->size - done < 1 << 20 ? i->size - done : 1 << 20;
            ok = get(&x.s, buffer, now, done) && put(fd, buffer, now);
            done += now;
        }
        uint8_t caps[LR_GUEST_CAPS_MAX];
        const size_t ncaps = ok ? ext4_caps(f, i, caps) : 0;
        if (ncaps && !lr_guest_caps_validate(caps, ncaps)) lr_guest_caps_set(fd, caps, ncaps, 0);
        if (fd >= 0) { futimens(fd, (struct timespec[2]) {{i->mtime, 0}, {i->mtime, 0}}); close(fd); }
        free(x.runs);
        if (ok && o->progress) { o->done += i->size; o->progress(o->done < o->total ? o->done / o->total : 1); }
    }
    free(i); free(dir.runs); free(names); free(buffer);
    return ok;
}
static uint32_t ext4_find(struct ext4 *f, uint32_t dir, const char *name) {
    struct inode *i = malloc(sizeof *i); struct ext4_file x = {0}; uint8_t *b = NULL; uint32_t found = 0;
    if (i && ext4_inode(f, dir, i) && i->size < 64 << 20 && ext4_file(&x, f, i) && (b = malloc(i->size + 1)) && get(&x.s, b, i->size, 0))
        for (size_t at = 0; at + 8 <= i->size && u16(b + at + 4) >= 8; at += u16(b + at + 4))
            if (u32(b + at) && b[at + 6] == strlen(name) && at + 8 + b[at + 6] <= i->size && !memcmp(b + at + 8, name, b[at + 6])) { found = u32(b + at); break; }
    free(i); free(x.runs); free(b);
    return found;
}

// ---- APEXes ------------------------------------------------------------------

struct zip { struct src *of; uint8_t *list; uint32_t n, size; uint64_t at; };
struct member { char name[512]; uint32_t method, crc, packed, size, attributes, flags; uint64_t at; };
static bool zip_open(struct zip *z, struct src *of) {
    uint8_t tail[65557]; const size_t n = of->size < sizeof tail ? of->size : sizeof tail;
    *z = (struct zip) {of};
    if (n < 22 || !get(of, tail, n, of->size - n)) return fail("An APEX in the image is damaged.");
    long e = n - 22; while (e >= 0 && u32(tail + e) != 0x06054b50) e--;
    if (e < 0) return fail("An APEX in the image is damaged.");
    z->n = u16(tail + e + 10); z->size = u32(tail + e + 12); z->at = u32(tail + e + 16);
    return z->size < 1 << 24 && (z->list = malloc(z->size + 1)) && get(of, z->list, z->size, z->at);
}
static bool zip_next(struct zip *z, uint32_t *o, struct member *m) {
    const uint8_t *e = z->list + *o; uint8_t local[30];
    if (*o + 46 > z->size || u32(e) != 0x02014b50) return false;
    const uint32_t n = u16(e + 28);
    if (n >= sizeof m->name || *o + 46 + n > z->size) return false;
    memcpy(m->name, e + 46, n); m->name[n] = 0;
    m->flags = u16(e + 8); m->method = u16(e + 10); m->crc = u32(e + 16); m->packed = u32(e + 20); m->size = u32(e + 24); m->attributes = u32(e + 38);
    if (!get(z->of, local, 30, u32(e + 42))) return false;
    m->at = u32(e + 42) + 30 + u16(local + 26) + u16(local + 28);
    *o += 46 + n + u16(e + 30) + u16(e + 32);
    return true;
}
static bool zip_find(struct zip *z, const char *name, struct member *m) {
    for (uint32_t o = 0; zip_next(z, &o, m); ) if (!strcmp(m->name, name)) return true;
    return false;
}
static bool inflate_to(struct src *of, const struct member *m, int fd) {
    z_stream s = {0}; uint8_t *in = malloc(1 << 20), *to = malloc(1 << 20); bool ok = in && to && inflateInit2(&s, -15) == Z_OK; int r = Z_OK;
    for (uint32_t done = 0; ok && r != Z_STREAM_END; ) {
        if (!s.avail_in) {
            const uint32_t now = m->packed - done < 1 << 20 ? m->packed - done : 1 << 20;
            if (!now) { ok = fail("An APEX in the image is damaged."); break; }
            ok = get(of, in, now, m->at + done); done += now; s.next_in = in; s.avail_in = now;
        }
        s.next_out = to; s.avail_out = 1 << 20;
        if (ok && (r = inflate(&s, 0)) != Z_OK && r != Z_STREAM_END) ok = fail("An APEX in the image is damaged.");
        ok = ok && put(fd, to, (1 << 20) - s.avail_out);
    }
    inflateEnd(&s); free(in); free(to);
    return ok;
}

struct bytes { uint8_t *p; size_t n, room; };
static void add(struct bytes *b, const void *p, size_t n) {
    if (b->n + n > b->room && !(b->p = reallocf(b->p, b->room = (b->n + n) * 2))) abort();
    if (p) memcpy(b->p + b->n, p, n); else memset(b->p + b->n, 0, n);
    b->n += n;
}
static void add16(struct bytes *b, uint32_t v) { add(b, (uint8_t[]) {v, v >> 8}, 2); }
static void add32(struct bytes *b, uint32_t v) { add16(b, v); add16(b, v >> 16); }
// An APEX without its file system. The package manager reads the rest: the manifest, and who signed it.
static bool light(struct out *o, struct zip *z, const char *to) {
    struct bytes b = {0}, list = {0}; struct member m; unsigned n = 0; bool ok = true;
    for (uint32_t at = 0; ok && zip_next(z, &at, &m); ) {
        if (!strcmp(m.name, "apex_payload.img") || !strcmp(m.name, "original_apex") || ends(m.name, "/")) continue;
        const uint32_t length = strlen(m.name), here = b.n, pad = m.method ? 0 : -(here + 30 + length + 4) & 3, extra = m.method ? 0 : 4 + pad;     // aligned, for who maps it
        for (int central = 0; central < 2; central++) {
            struct bytes *w = central ? &list : &b;
            add32(w, central ? 0x02014b50 : 0x04034b50); if (central) add16(w, 20);
            add16(w, 20); add16(w, m.flags & 0x800); add16(w, m.method); add16(w, 0); add16(w, 0x3a21); add32(w, m.crc); add32(w, m.packed); add32(w, m.size); add16(w, length);
            add16(w, central ? 0 : extra);
            if (central) { add16(w, 0); add16(w, 0); add16(w, 0); add32(w, m.attributes); add32(w, here); }
            add(w, m.name, length);
        }
        if (extra) { add16(&b, 0xd935); add16(&b, pad); add(&b, NULL, pad); }
        const size_t data = b.n; add(&b, NULL, m.packed);
        ok = m.packed < 1 << 26 && get(z->of, b.p + data, m.packed, m.at);
        n++;
    }
    uint8_t end[24];
    if (ok && z->at > 24 && get(z->of, end, 24, z->at - 24) && !memcmp(end + 8, "APK Sig Block 42", 16)) {
        const uint64_t size = u64(end) + 8;
        if (size < 1 << 24 && size <= z->at) { const size_t data = b.n; add(&b, NULL, size); ok = get(z->of, b.p + data, size, z->at - size); }
    }
    const uint32_t start = b.n;
    add(&b, list.p, list.n);
    add32(&b, 0x06054b50); add32(&b, 0); add16(&b, n); add16(&b, n); add32(&b, list.n); add32(&b, start); add16(&b, 0);
    ok = ok && out_text(o, to, S_IFREG | 0644, b.p, b.n);
    free(b.p); free(list.p);
    return ok;
}
static uint64_t varint(const uint8_t **p, const uint8_t *end) {
    uint64_t v = 0; int s = 0;
    while (*p < end) { const uint8_t c = *(*p)++; v |= (uint64_t) (c & 127) << s; s += 7; if (c < 128 || s > 63) break; }
    return v;
}

struct apexes { char *info; size_t n; };
// Support Runner system and product APEX companions (Android Runner 3e1db1e).
static bool apex(struct out *o, struct src *file, struct src *converted, const char *product, const char *tmp, struct apexes *all) {
    struct zip z = {0}, inner = {0}; struct member m; struct file_src original, payload; struct part_src stored; int fd = -1, fd2 = -1; bool ok = zip_open(&z, file);
    struct zip *in = &z;
    if (ok && zip_find(&z, "original_apex", &m)) {                 // a compressed one
        stored = part_src(file, m.at, m.size);
        if (m.method) { ok = (fd = temporary(tmp)) >= 0 && inflate_to(file, &m, fd); original = file_src(fd); }
        ok = ok && zip_open(&inner, m.method ? &original.s : &stored.s); in = &inner;
    }
    struct ext4 f = {0}; struct part_src part;
    ok = ok && (zip_find(in, "apex_payload.img", &m) || fail("An APEX in the image has no contents."));
    if (ok && m.method) { ok = (fd2 = temporary(tmp)) >= 0 && inflate_to(in->of, &m, fd2); payload = file_src(fd2); }
    if (ok) {
        part = part_src(in->of, m.at, m.size);
        struct src *data = m.method ? &payload.s : &part.s;
        // Android 17 can ship APEXes with EROFS payloads.
        // Use the builder's ext4 copy for extraction only, reading metadata from the original APEX.
        uint32_t magic;
        if (converted && get(data, &magic, sizeof magic, 1024) && magic == 0xe0f5e1e2) data = converted;
        ok = ext4_open(&f, data);
    }
    // Its name and version are in the manifest, a protobuf.
    char name[200] = "", path[600]; uint64_t version = 1;
    const uint32_t at = ok ? ext4_find(&f, 2, "apex_manifest.pb") : 0;
    struct inode *i = at ? malloc(sizeof *i) : NULL; struct ext4_file x = {0}; uint8_t text[4096];
    if (i && ext4_inode(&f, at, i) && i->size <= sizeof text && ext4_file(&x, &f, i) && get(&x.s, text, i->size, 0))
        for (const uint8_t *p = text, *end = text + i->size; p < end; ) {
            const uint64_t tag = varint(&p, end), v = varint(&p, end);
            if ((tag & 7) == 2) { if (v > (uint64_t) (end - p)) break; if (tag >> 3 == 1) snprintf(name, sizeof name, "%.*s", (int) v, p); p += v; }
            else if (tag >> 3 == 2) version = v;
        }
    free(i); free(x.runs);
    ok = ok && ((*name && !strchr(name, '/') && *name != '.') || fail("An APEX in the image has no name."));
    // Never used here.
    if (ok && strcmp(name, "com.android.apex.cts.shim") && strcmp(name, "com.android.compos")) {
        snprintf(path, sizeof path, "/apex/%s", name);
        ok = extract(o, &f, 2, path, strcmp(name, "com.android.virt") ? skip_apex : skip_virt, 0);
        if (product) snprintf(path, sizeof path, "/system/product/apex/%s", product);
        else snprintf(path, sizeof path, "/system/apex/%s.apex", name);
        ok = ok && light(o, in, path);
        char *line = NULL;
        asprintf(&line, "%s    <apex-info moduleName=\"%s\" modulePath=\"%s\" preinstalledModulePath=\"%s\" versionCode=\"%llu\" versionName=\"\" isFactory=\"true\" isActive=\"true\" "
            "lastUpdateMillis=\"0\" provideSharedApexLibs=\"false\" partition=\"%s\"></apex-info>\n", all->info ? all->info : "", name, path, path, (unsigned long long) version, product ? "PRODUCT" : "SYSTEM");
        free(all->info); all->info = line;
    }
    free(z.list); free(inner.list); free(f.groups);
    if (fd >= 0) close(fd);
    if (fd2 >= 0) close(fd2);
    return ok;
}
static bool apex_dir(struct out *o, struct ext4 *f, uint32_t dir, bool product, const char *tmp, struct apexes *all) {
    struct inode *i = malloc(sizeof *i); struct ext4_file x = {0}; uint8_t *b = NULL;
    bool ok = i && ext4_inode(f, dir, i) && ext4_file(&x, f, i) && i->size < 1 << 24 && (b = malloc(i->size + 1)) && get(&x.s, b, i->size, 0);
    const size_t size = ok ? i->size : 0;
    for (size_t at = 0; ok && at + 8 <= size && u16(b + at + 4) >= 8; at += u16(b + at + 4)) {
        size_t length = u16(b + at + 4);
        if (length > size - at || b[at + 6] > length - 8 || memchr(b + at + 8, '/', b[at + 6]) || memchr(b + at + 8, 0, b[at + 6])) {
            ok = fail("Invalid APEX directory entry.");
            break;
        }
        char name[256]; snprintf(name, sizeof name, "%.*s", b[at + 6], b + at + 8);
        if (!u32(b + at) || (!ends(name, ".apex") && !ends(name, ".capex"))) continue;
        struct ext4_file a = {0}, converted = {0};
        char copy[264]; snprintf(copy, sizeof copy, "%s.ext4", name);
        const uint32_t alt = ext4_find(f, dir, copy);
        // Only flatten converted packages on product, such as Android 17 GmsCore.
        if (product && !alt) continue;
        if (alt) ok = ext4_inode(f, alt, i) && (i->mode & S_IFMT) == S_IFREG && ext4_file(&converted, f, i);
        ok = ok && ext4_inode(f, u32(b + at), i) && ext4_file(&a, f, i) && apex(o, &a.s, alt ? &converted.s : NULL, product ? name : NULL, tmp, all);
        free(converted.runs); free(a.runs);
    }
    free(i); free(x.runs); free(b);
    return ok;
}
static bool all_apexes(struct out *o, struct ext4 *f, const char *tmp) {
    const uint32_t system = ext4_find(f, 2, "system"), dir = system ? ext4_find(f, system, "apex") : 0;
    if (!dir) return fail("This is not a system image of Android 10 or later.");
    struct apexes all = {0};
    bool ok = out_dir(o, "/system/apex", 0755, 0, 0) && apex_dir(o, f, dir, false, tmp, &all);
    const uint32_t product = ext4_find(f, system, "product");
    struct inode i;
    if (ok && product && ext4_inode(f, product, &i) && (i.mode & S_IFMT) == S_IFDIR) {
        const uint32_t extra = ext4_find(f, product, "apex");
        if (extra) ok = apex_dir(o, f, extra, true, tmp, &all);
    }
    char *text = NULL;
    const int n = asprintf(&text, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<apex-info-list>\n%s</apex-info-list>\n", all.info ? all.info : "");
    ok = ok && out_text(o, "/apex/apex-info-list.xml", S_IFREG | 0644, text, n);
    free(text); free(all.info);
    return ok;
}

// ---- the app's own parts -----------------------------------------------------

// The vendor partition; ART, whose Java code stays that of the image, since the framework may count on
// changes there; and the parts below it, which are the same in all of Android 16 and are changed here.
static const char *const parts_[] = {"/vendor", "/apex/com.android.art/bin", "/apex/com.android.art/lib64", "/apex/com.android.runtime", "/system/apex/com.android.runtime.apex",
    "/system/bin/app_process64", "/system/bin/ios-hals", "/system/bin/bootstrap", "/system/lib64/bootstrap", "/system/framework/ios-services.jar", "/system/product/app/IosWebView/IosWebView.apk"};
#define PARTS (sizeof parts_ / sizeof *parts_)
bool gsi_is_part(const char *path) {
    if (!strcmp(path, "meta.db") || !strcmp(path, "data")) return true;
    if (strncmp(path, "data/", 5)) return false;
    path += 4;
    if (strstr(path, "/oat/")) return false;
    for (unsigned i = 0; i < PARTS; i++) if (under(path, parts_[i]) || under(parts_[i], path)) return true;
    return !strcmp(path, "/system/etc") || !strcmp(path, "/system/etc/classpaths") || !strcmp(path, "/system/etc/classpaths/systemserverclasspath.pb");
}
static bool make_dirs(struct out *o, const char *path) {
    char dir[1024]; strlcpy(dir, path, sizeof dir);
    for (char *s = dir + 1; (s = strchr(s, '/')); *s++ = '/') { *s = 0; if (!described(o, dir, NULL) && !out_dir(o, dir, 0755, 0, 0)) return false; }
    return true;
}
// One UI uses its own linker and bionic ABI, including Samsung extensions
// used before /apex is available. Only replace their allocators.
static bool stock_part(struct out *o, const char *part) {
    return !o->oneui || (strcmp(part, "/apex/com.android.runtime") && strcmp(part, "/system/apex/com.android.runtime.apex")
        && strcmp(part, "/system/bin/bootstrap") && strcmp(part, "/system/lib64/bootstrap"));
}
static bool oneui_parts(struct out *o, const char *from) {
    char dir[PATH_MAX];
    if (snprintf(dir, sizeof dir, "%s/oneui", from) >= sizeof dir) return fail("The path is too long.");
    char *roots[] = {dir, NULL};
    FTS *tree = fts_open(roots, FTS_NOCHDIR | FTS_PHYSICAL, NULL);
    if (!tree) return fail_errno(dir);
    bool ok = true;
    FTSENT *e;
    while (ok && (e = fts_read(tree))) {
        if (e->fts_info == FTS_D || e->fts_info == FTS_DP) continue;
        if (e->fts_info != FTS_F) { ok = fail("Invalid One UI support files."); break; }
        const char *path = e->fts_path + strlen(dir);
        bool exec = under(path, "/system/bin") || ends(path, ".sh");
        ok = make_dirs(o, path);
        if (!ok) break;
        forget(o, path);
        unlinkat(o->root, path + 1, 0);
        ok = (!clonefileat(AT_FDCWD, e->fts_path, o->root, path + 1, 0) || fail_errno(path)) &&
            describe(o, path, &(struct ish_stat){S_IFREG | (exec ? 0755 : 0644), 0, 0, 0});
    }
    if (ok && errno) ok = fail_errno(dir);
    fts_close(tree);
    return ok;
}
static bool put_parts(struct out *o, const char *from) {
    char path[1100]; sqlite3 *db = NULL; sqlite3_stmt *all = NULL; bool ok = true;
    if (o->oneui) {
        snprintf(path, sizeof path, "%s/oneui/apex/com.android.runtime/lib64/bionic/libc.so", from);
        if (access(path, R_OK)) return fail("This build needs the One UI 9 support files. Run tools/oneui.sh with the S938BXXSEDZL1 image and rebuild the Mac app.");
    }
    for (unsigned i = 0; ok && i < PARTS; i++) if (stock_part(o, parts_[i])) ok = out_remove(o, parts_[i]);
    snprintf(path, sizeof path, "%s/meta.db", from);
    ok = ok && ((sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "select path, stat from paths join stats using (inode) order by path", -1, &all, NULL) == SQLITE_OK) || fail("The app's own system image is damaged."));
    snprintf(path, sizeof path, "%s/data", from);
    const int root = ok ? open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
    while (ok && sqlite3_step(all) == SQLITE_ROW) {
        snprintf(path, sizeof path, "%.*s", sqlite3_column_bytes(all, 0), (const char *) sqlite3_column_blob(all, 0));
        bool mine = false;
        for (unsigned i = 0; i < PARTS && !mine; i++) mine = under(path, parts_[i]) && stock_part(o, parts_[i]);
        if (!mine || strstr(path, "/oat/") || ends(path, "/oat") || sqlite3_column_bytes(all, 1) != sizeof(struct ish_stat)) continue;
        struct ish_stat st; memcpy(&st, sqlite3_column_blob(all, 1), sizeof st);
        ok = make_dirs(o, path);
        if ((st.mode & S_IFMT) == S_IFDIR) { ok = ok && out_dir(o, path, st.mode, st.uid, st.gid); continue; }
        unlinkat(o->root, path + 1, 0);
        ok = ok && (!clonefileat(root, path + 1, o->root, path + 1, 0) || fail_errno(path)) && describe(o, path, &st);
    }
    sqlite3_finalize(all); sqlite3_close(db);
    if (ok && o->oneui) ok = oneui_parts(o, from);
    // Our part of system_server is one more entry in the list of its jars.
    static const char jar[] = "/system/framework/ios-services.jar", list[] = "/system/etc/classpaths/systemserverclasspath.pb";
    size_t n = 0; char *old = ok ? in_text(o, list, &n) : NULL;
    if (ok && !old) ok = fail("This image cannot be used: it has no list of Java libraries. It has to be Android 16.");
    if (old && !memmem(old, n, jar, sizeof jar - 1)) {
        struct bytes b = {0}; add(&b, old, n);
        add(&b, (uint8_t[]) {'\n', sizeof jar - 1 + 4, '\n', sizeof jar - 1}, 4); add(&b, jar, sizeof jar - 1); add(&b, (uint8_t[]) {0x10, 2}, 2);
        ok = replace(o, list, b.p, b.n);
        free(b.p);
    }
    free(old);
    if (root >= 0) close(root);
    return ok;
}

// ---- code that cannot work as it is --------------------------------------------
// BoringSSL compares a hash of its machine code with one made at build time. Here the code is
// translated afterwards (tools/elfpack), so that test never passes.
//
// All processes share one address space of 64 GB, so none can have what Android reserves for
// hardening: 2 GB per process for the table of calls between libraries (CFI), and 16 MB per thread to
// hide the shadow call stack in. That one gets its 16 KB and as much of a guard. And the linker leaves
// up to 62 MB free in front of every larger library, at random, which is a gigabyte per app.

#define RET 0xd65f03c0
#define NOP 0xd503201f
static const struct patch { const char *function; uint32_t code[2]; struct { uint32_t from, to; } change[2]; } patches[] = {   // what it starts with, or instructions to replace in it
    {"BORINGSSL_integrity_test", {0x52800020, RET}},                       // mov w0, #1; ret
    {"__dl__ZN15CFIShadowWriter15InitialLinkDoneEP6soinfo", {0x52800020, RET}}, {"__cfi_slowpath", {RET}}, {"__cfi_slowpath_diag", {RET}},
    {"_Z24__init_additional_stacksP18pthread_internal_t", {0}, {{0x52a02001, 0x52900001}, {0x52807fe0, 0x52800020}}},    // mov w1, #16M -> #32K; mov w0, #1023 -> #1 (random places)
    {"pthread_exit", {0}, {{0x52a02001, 0x52900001}}},
    {"__dl__ZN9ElfReader4LoadEP20address_space_params", {0}},                                                       // see patch_load
    // Nor at a random distance from where the kernel puts it: signed code of an earlier process is used again there (native_mem.c).
    {"__dl_arc4random_uniform", {0x52800000, RET}},                        // mov w0, #0; ret
    // The place that every app keeps for WebView; it finds one when it is used.
    {"_ZN7android12_GLOBAL__N_119ReserveAddressSpaceEP7_JNIEnvP7_jclassl", {0x52800000, RET}},
    // Libraries inside an APK would have to be used from there; as files they are translated. They may be for 4K pages, too.
    {"_ZN7androidL17copyFileIfChangedEP7_JNIEnvPvPNS_9ZipFileROES2_PKc", {0}, {{0x3940013b, 0x5280003b}}},                // ldrb w27 (extract?) -> 1
    {"_ZN7androidL66com_android_internal_content_NativeLibraryHelper_checkApkAlignmentEP7_JNIEnvP7_jclasslP8_jstringS5_hh", {0x52800000, RET}},
};
static const char *const patched_files[] = {"libcrypto", "stable_cronet_libcrypto", "libc.so", "libdl.so", "linker64", "libwebviewchromium_loader", "libandroid_runtime.so"};

static int patch_symbols(uint8_t *image, size_t size, const uint8_t *b, size_t n, bool *done);
// ElfReader::Load goes on to leave that room if the library crosses 2 MB: cmp x?, #0x200000; b.hs. Each
// version of the compiler puts other registers, distances and instructions there. False if it is not found.
static bool patch_load(uint32_t *code, uint64_t n) {
    // The linker aligns libraries to 256 KB, for page tables that phones share; half of that is lost between them. To 16 KB.
    for (uint64_t k = 0; k < n; k++) if ((code[k] & ~31u) == 0x52a00080) code[k] = 0x52880000 | (code[k] & 31);   // mov w?, #0x40000
    unsigned found = 0;
    for (uint64_t k = 0; k < n; k++) {
        if ((code[k] & ~(31u << 5)) != 0xf148001f) continue;
        for (uint64_t i = k + 1; i < n && i <= k + 4; i++)
            if ((code[i] & 0xff00001f) == 0x54000002 || code[i] == NOP) { code[i] = NOP; found++; break; }     // or it was changed before
    }
    return found == 1;
}
static int patch_function(uint8_t *b, size_t size, const char *name, uint64_t v, uint64_t length, bool *done) {
    for (unsigned p = 0; p < sizeof patches / sizeof *patches; p++) {
        if (done[p] || strcmp(name, patches[p].function)) continue;
        const uint64_t phoff = u64(b + 32); const unsigned n = u16(b + 56);
        for (unsigned i = 0; i < n && phoff + (i + 1) * 56 <= size; i++) {
            const uint8_t *h = b + phoff + i * 56; const uint64_t off = u64(h + 8), va = u64(h + 16), file = u64(h + 32);
            if (u32(h) != 1 || v < va || v >= va + file) continue;
            const uint64_t at = off + v - va;
            if (at > size || length > size - at || at % 4) return -1;
            uint32_t *code = (uint32_t *) (b + at);
            done[p] = true;
            if (patches[p].code[0]) { code[0] = patches[p].code[0]; if (patches[p].code[1]) code[1] = patches[p].code[1]; return 1; }
            if (strstr(name, "ElfReader4Load")) return patch_load(code, length / 4) ? 1 : -1;
            for (unsigned c = 0; c < 2 && patches[p].change[c].from; c++) {
                unsigned hits = 0; bool before = false;                // was it changed before?
                for (uint64_t k = 0; k < length / 4; k++) { before |= code[k] == patches[p].change[c].to; if (code[k] == patches[p].change[c].from) { code[k] = patches[p].change[c].to; hits++; } }
                if (hits != 1 && (hits || !before)) return -1;
            }
            return 1;
        }
    }
    return 0;
}
static uint8_t *unxz(const uint8_t *b, size_t n, size_t *size) {
    struct archive *a = archive_read_new(); struct archive_entry *e; struct bytes to = {0}; uint8_t part[65536]; ssize_t r = -1;
    archive_read_support_filter_all(a); archive_read_support_format_raw(a);
    if (!archive_read_open_memory(a, b, n) && !archive_read_next_header(a, &e)) while ((r = archive_read_data(a, part, sizeof part)) > 0 && to.n < 1 << 26) add(&to, part, r);
    archive_read_free(a);
    if (r < 0) { free(to.p); return NULL; }
    *size = to.n;
    return to.p;
}
// b: the ELF file whose symbols are read, which is image or a smaller one in it. Returns how many functions were changed, or -1.
static int patch_symbols(uint8_t *image, size_t size, const uint8_t *b, size_t n, bool *done) {
    if (n < 64 || memcmp(b, "\177ELF\2", 5)) return 0;
    const uint64_t shoff = u64(b + 40); const unsigned count = u16(b + 60), names = u16(b + 62); int hits = 0;
    if (shoff > n || (uint64_t) count * 64 > n - shoff || names >= count) return 0;
    #define SECTION(i) (b + shoff + (size_t) (i) * 64)
    #define INSIDE(s) (u64((s) + 24) <= n && u64((s) + 32) <= n - u64((s) + 24))
    for (unsigned i = 0; i < count; i++) {
        const uint8_t *s = SECTION(i), *in = b + u64(s + 24); const uint32_t type = u32(s + 4); const uint64_t length = u64(s + 32);
        if (type != 8 && !INSIDE(s)) continue;
        if (type == 2 || type == 11) {
            if (u32(s + 40) >= count) continue;
            const uint8_t *t = SECTION(u32(s + 40)); const uint64_t room = u64(t + 32);
            if (!INSIDE(t) || !room || b[u64(t + 24) + room - 1]) continue;
            for (uint64_t o = 0; o + 24 <= length; o += 24)
                if (u16(in + o + 6) && u64(in + o + 8) && u32(in + o) < room) {
                    const int r = patch_function(image, size, (const char *) b + u64(t + 24) + u32(in + o), u64(in + o + 8), u64(in + o + 16), done);
                    if (r < 0) return -1;
                    hits += r;
                }
        } else if (type == 1) {
            const uint8_t *t = SECTION(names); const uint64_t name = u32(s);
            if (!INSIDE(t) || name + 15 > u64(t + 32) || memcmp(b + u64(t + 24) + name, ".gnu_debugdata", 15)) continue;
            size_t m; uint8_t *more = unxz(in, length, &m);
            const int r = more ? patch_symbols(image, size, more, m, done) : 0;
            free(more);
            if (r < 0) return -1;
            hits += r;
        }
    }
    return hits;
}
// A string in Dalvik's code. NULL if it is not there.
static const char *dex_string(const uint8_t *dex, size_t size, uint32_t k) {
    const uint32_t n = u32(dex + 56), ids = u32(dex + 60);
    if (k >= n || ids > size || (uint64_t) n * 4 > size - ids) return NULL;
    uint32_t at = u32(dex + ids + k * 4);
    while (at < size && dex[at] & 0x80) at++;              // its length is in front
    return at < size && memchr(dex + at, 0, size - at) ? (const char *) dex + at + 1 : NULL;
}
static bool dex_method(const uint8_t *dex, size_t size, uint32_t k, const char *class, const char *name) {
    const uint32_t types = u32(dex + 64), type_ids = u32(dex + 68), n = u32(dex + 88), ids = u32(dex + 92);
    if (k >= n || ids > size || (uint64_t) n * 8 > size - ids || type_ids > size || (uint64_t) types * 4 > size - type_ids || u16(dex + ids + k * 8) >= types) return false;
    const char *c = dex_string(dex, size, u32(dex + type_ids + u16(dex + ids + k * 8) * 4)), *m = dex_string(dex, size, u32(dex + ids + k * 8 + 4));
    return c && m && !strcmp(c, class) && !strcmp(m, name);
}
// Settings crashes on its page for sound if there is no Bluetooth. MediaOutputPreferenceController.onStart registers with
// Bluetooth if that is there, and then with LocalMediaManager, which has nothing to register with then. In Dalvik's code:
// if-eqz v?, +13; iget-object; invoke-virtual; move-result-object; iget-object; invoke-virtual; iget-object; if-eqz v?, +5;
// invoke-virtual (registerCallback); return-void. The first condition goes to the end instead, +20.
static bool patch_settings(struct out *o, const char *path) {
    const int fd = openat(o->root, path + 1, O_RDWR | O_CLOEXEC); struct stat st; uint8_t *b = MAP_FAILED; bool changed = false;
    if (fd < 0) return errno == ENOENT || fail_errno(path);
    struct file_src file = file_src(fd); struct zip z = {0}; struct member m;
    if (fstat(fd, &st) || (b = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED || !zip_open(&z, &file.s)) goto out;
    for (uint32_t at = 0, entry = 0; !changed && zip_next(&z, &at, &m); entry = at) {
        // As they are in a package, or this could not change them. Then it stays as it is.
        if (strncmp(m.name, "classes", 7) || !ends(m.name, ".dex") || m.method || m.at + m.size > (uint64_t) st.st_size || m.size < 112) continue;
        uint8_t *dex = b + m.at, *found = NULL; unsigned hits = 0;
        for (size_t i = u32(dex + 108) & ~1u; i + 42 <= m.size; i += 2) {        // from data_off on
            uint8_t *c = dex + i;
            if (c[0] != 0x38 || u16(c + 2) != 13 || c[4] != 0x54 || c[8] != 0x6e || c[14] != 0x0c || c[16] != 0x54 || c[20] != 0x6e || c[26] != 0x54 ||
                c[30] != 0x38 || u16(c + 32) != 5 || c[34] != 0x6e || u16(c + 40) != 0x0e) continue;
            if (dex_method(dex, m.size, u16(c + 36), "Lcom/android/settingslib/media/LocalMediaManager;", "registerCallback")) { found = c; hits++; }
        }
        if (hits != 1) continue;
        found[2] = 20;
        // Its checksum, and that of the package's list, by which ART sees that what was compiled is not for this.
        const uint32_t sum = (uint32_t) adler32(1, dex + 12, m.size - 12), local = u32(z.list + entry + 42);
        for (int i = 0; i < 4; i++) dex[8 + i] = sum >> 8 * i;
        const uint32_t crc = (uint32_t) crc32(0, dex, m.size);
        for (int i = 0; i < 4; i++) b[z.at + entry + 16 + i] = b[local + 14 + i] = crc >> 8 * i;
        changed = true;
    }
out:
    free(z.list);
    if (b != MAP_FAILED) munmap(b, st.st_size);
    close(fd);
    if (!changed) return true;
    fprintf(stderr, "gsi: %s changed\n", path);
    char oat[1100]; snprintf(oat, sizeof oat, "%.*s/oat", (int) (base(path) - path - 1), path);
    return out_remove(o, oat);
}
static bool patch_all(struct out *o) {
    sqlite3_stmt *all = NULL; bool ok = true; int hits = 0;
    sqlite3_prepare_v2(o->db, "select path, stat from paths join stats using (inode)", -1, &all, NULL);
    while (ok && sqlite3_step(all) == SQLITE_ROW) {
        char path[1100]; snprintf(path, sizeof path, "%.*s", sqlite3_column_bytes(all, 0), (const char *) sqlite3_column_blob(all, 0));
        bool wanted = false; const char *name = base(path);
        for (unsigned i = 0; i < sizeof patched_files / sizeof *patched_files; i++) wanted |= !strncmp(name, patched_files[i], strlen(patched_files[i]));
        if (!wanted || under(path, "/data") || (((const struct ish_stat *) sqlite3_column_blob(all, 1))->mode & S_IFMT) != S_IFREG) continue;
        size_t n = 0; uint8_t *b = (uint8_t *) in_text(o, path, &n); bool done[sizeof patches / sizeof *patches] = {0};
        const int r = b && n > 64 ? patch_symbols(b, n, b, n, done) : 0;
        if (r > 0) ok = replace(o, path, b, n), hits += r;
        else if (r < 0) ok = fail("%s is not as expected. The image has to be Android 16.", path);
        free(b);
    }
    sqlite3_finalize(all);
    fprintf(stderr, "gsi: %d functions changed\n", hits);
    static const char *const settings[] = {"/system/system_ext/priv-app/Settings/Settings.apk", "/system/priv-app/Settings/Settings.apk", "/system/product/priv-app/Settings/Settings.apk"};
    for (unsigned i = 0; ok && !o->oneui && i < 3; i++) ok = patch_settings(o, settings[i]);
    return ok;
}

// ---- boot scripts ----------------------------------------------------------------
// They are made to fit a machine without partitions, kernel modules, radios or verified boot, on
// which every process counts.

// Daemons with nothing to do here. Their files stay, without content.
static const char daemons[] = " apexd bootstat cppreopts dmesgd flags_health_check gsid heapprofd init-mmd-prop kcmdlinectrl llkd logd lpdumpd misctrl mtectrl netbpfload netd odsign "
    "perfetto init-perfetto prefetch prng_seeder recovery-persist recovery-refresh rss_hwm_reset simpleperf snapuserd storaged traced_perf tradeinmode update_engine update_verifier "
    "usbd virtual_camera.hal atrace incidentd atrace_userdebug profcollectd clean_scratch_files charger init.vndk-nodef ";
// Steps that would wait for those.
static const char *const steps[] = {"^exec_start (init_dev_config|apexd-bootstrap|art_boot|apexd-snapshotde|bpfloader|boringssl_[a-z0-9_]+)$", "^(re)?start (apexd|logd|logd-reinit|odsign|netd|ueventd)$",
    "^wait_for_prop (apexd|odsign|keystore)[^ ]* .*", "^exec - system system -- /system/bin/vdc .*", "^exec - media_rw .*chattr.*",
    "^(installkey|verity_update_state|mount|umount|mount_all|swapon_all|load_system_props)( .*)?$", "^exec - virtualizationservice .*"};

static bool fit_script(struct out *o, const char *path) {
    char name[200]; snprintf(name, sizeof name, " %s", base(path)); name[strlen(name) - 3] = ' '; name[strlen(name) - 2] = 0;
    char *text = in_text(o, path, NULL); bool ok = true;
    // Generic images look for what is wrong with the vendor partition of the phone they got on, and repair it. This one is made for them.
    const bool repair = text && (strstr(text, "phhsu_daemon") || strstr(text, "/phh-") || strstr(text, "vndk-detect"));
    // The phone's Fkeymaster and kernel dump collectors are absent. Samsung's
    // dumpstate walks every guest thread on an ANR and can crash the host.
    bool unsupported = o->oneui && !strcmp(name, " fabric_crypto ");
    if (text && o->oneui && !strcmp(name, " dumpstate ")) {
        // The Samsung ANR handler requires ctl.start bugreportm to work.
        // Direct users to the app log when the phone collector is unavailable.
        const char diagnostic[] = "service bugreportm /system/bin/log -t Androidios Kernel dump unavailable. See android.log\n"
            "    class main\n    user shell\n    disabled\n    oneshot\n";
        ok = replace(o, path, diagnostic, sizeof diagnostic - 1);
    } else if (text && (strstr(daemons, name) || repair || unsupported)) {
        char *to = text;                                    // comments stay: libmeminfo finds the release in netbpfload's
        for (char *s = text, *next; *s; s = next) { next = strchr(s, '\n'); next = next ? next + 1 : s + strlen(s); if (*s == '#') { memmove(to, s, next - s); to += next - s; } }
        ok = replace(o, path, text, to - text);
    } else if (text && !strcmp(path, "/system/etc/init/hw/init.rc")) {
        regex_t r[sizeof steps / sizeof *steps]; const unsigned n = sizeof steps / sizeof *steps;
        for (unsigned i = 0; i < n; i++) regcomp(&r[i], steps[i], REG_EXTENDED | REG_NOSUB);
        struct bytes b = {0};
        for (char *s = text, *next; *s; s = next) {
            next = strchr(s, '\n'); next = next ? next + 1 : s + strlen(s);
            char line[1024]; const char *from = s; while (*from == ' ' || *from == '\t') from++;
            size_t length = next - from; while (length && isspace((unsigned char) from[length - 1])) length--;
            snprintf(line, sizeof line, "%.*s", (int) length, from);
            bool drop = false;
            for (unsigned i = 0; i < n; i++) drop |= !regexec(&r[i], line, 0, NULL, 0);
            // Android 17 vold expects the checkpoint query before the boot commit.
            if (o->oneui && !strcmp(line, "exec - system system -- /system/bin/vdc checkpoint prepareCheckpoint")) drop = false;
            if (!drop) add(&b, s, next - s);
            // DeX over USB has no corresponding hardware here.
            if (o->oneui && !strcmp(line, "service ss_conn_daemon2_service /system/bin/ss_conn_daemon2") &&
                strncmp(next, "    disabled\n", 13)) add(&b, "    disabled\n", 13);
        }
        for (unsigned i = 0; i < n; i++) regfree(&r[i]);
        ok = replace(o, path, b.p, b.n);
        free(b.p);
    }
    free(text);
    return ok;
}
static bool fit(struct out *o) {
    sqlite3_stmt *all = NULL; bool ok = patch_all(o);
    sqlite3_prepare_v2(o->db, "select path from paths where path like '/system/%.rc' or path like '/apex/%.rc'", -1, &all, NULL);
    while (ok && sqlite3_step(all) == SQLITE_ROW) {
        char path[1100]; snprintf(path, sizeof path, "%.*s", sqlite3_column_bytes(all, 0), (const char *) sqlite3_column_blob(all, 0));
        if (under(path, "/system")) ok = fit_script(o, path);
    }
    sqlite3_finalize(all);
    // Google's setup cannot be left without signing in, and Google may refuse that on a device it does not know.
    // An account can be added later in Settings.
    static const char *const props[] = {"/system/build.prop", "/system/product/etc/build.prop"};
    for (int i = 0; !o->oneui && i < 2; i++) {
        char *all = in_text(o, props[i], NULL), *mode = all ? strstr(all, "ro.setupwizard.mode=") : NULL;
        if (mode && (!strncmp(mode + 20, "OPTIONAL", 8) || !strncmp(mode + 20, "REQUIRED", 8))) { memcpy(mode + 20, "DISABLED", 8); ok = ok && replace(o, props[i], all, strlen(all)); }
        free(all);
    }
    // There are no virtual machines to compile in.
    char *text = in_text(o, "/system/system_ext/etc/build.prop", NULL), *s = text ? strstr(text, "isolated_compilation_enabled=true") : NULL;
    if (s) { memcpy(s, "isolated_compilation_enabled=0   ", 33); ok = ok && replace(o, "/system/system_ext/etc/build.prop", text, strlen(text)); }
    free(text);
    // Every process loads these for itself, where Android's share what the zygote has. The boot image has them initialized; the rest is loaded when used.
    static const char none[] = "# none: see app/Gsi.c\n";
    ok = ok && replace(o, "/system/etc/preloaded-classes", none, sizeof none - 1);
    // It stops a process with ptrace, which never ends here: after one app was slow, the service manager hung. Without it there are no tombstones; use tools/symbols.py.
    return ok && replace(o, "/apex/com.android.runtime/bin/crash_dump64", "", 0);
}

// ---- all of it ---------------------------------------------------------------------

static void set_error(char *error, unsigned size) { why = error; why_size = size; if (size) *error = 0; }

// The image itself, out of what it is packed in.
static int image_open(const char *path, const char *tmp, void (*progress)(double)) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC); uint8_t start[1100] = {0}; struct stat st;
    if (fd < 0 || fstat(fd, &st)) { fail_errno("Opening the image"); return -1; }
    pread(fd, start, sizeof start, 0);
    if (u16(start + 1024 + 0x38) == 0xef53 || u32(start) == 0xed26ff3a || u32(start + 1024) == 0xe0f5e1e2) return fd;
    close(fd);
    struct archive *a = archive_read_new(); struct archive_entry *e; int to = -1; bool ok = false; uint8_t *b = malloc(1 << 20);
    archive_read_support_filter_all(a); archive_read_support_format_zip(a); archive_read_support_format_7zip(a); archive_read_support_format_raw(a);
    if (archive_read_open_filename(a, path, 1 << 20)) { fail("This is not a system image."); goto out; }
    while (!archive_read_next_header(a, &e)) {
        const char *name = archive_entry_pathname(e); ssize_t n; uint64_t done = 0; const int64_t size = archive_entry_size(e);
        // One of several, as in Google's; a compressed file has no name.
        if (!name || (strcmp(name, "data") && (!ends(name, ".img") || (strstr(name, "vbmeta") || strstr(name, "boot") || strstr(name, "vendor"))))) continue;
        if ((to = temporary(tmp)) < 0) goto out;
        while ((n = archive_read_data(a, b, 1 << 20)) > 0) {
            if (!put(to, b, n)) goto out;
            done += n;
            if (progress) progress(size > 0 ? (double) done / size : (double) archive_filter_bytes(a, -1) / st.st_size);
        }
        ok = n == 0 || fail("The image could not be unpacked: %s", archive_error_string(a));
        goto out;
    }
    fail("There is no system image in this file.");
out:
    archive_read_free(a); free(b);
    if (!ok && to >= 0) close(to);
    return ok ? to : -1;
}

static void (*show)(double);
static void first_part(double p) { if (show) show(p * 0.4); }
static void second_part(double p) { if (show) show(0.4 + p * 0.55); }

static bool detect_oneui(struct out *o, struct ext4 *f, uint32_t system, const char *parts) {
    uint32_t etc = ext4_find(f, system, "etc");
    if (!etc || !ext4_find(f, etc, "floating_feature.xml")) return true;
    struct inode *i = malloc(sizeof *i);
    struct ext4_file x = {0};
    uint32_t prop = ext4_find(f, system, "build.prop");
    char *text = NULL;
    const char release[] = "\nro.build.version.incremental=S938BXXSEDZL1\n";
    o->oneui = prop && i && ext4_inode(f, prop, i) && i->size <= (1 << 20) && ext4_file(&x, f, i) &&
        (text = malloc(i->size)) && get(&x.s, text, i->size, 0) && memmem(text, i->size, release, sizeof release - 1);
    free(i); free(x.runs); free(text);
    if (!o->oneui) return fail("This Samsung firmware is unsupported. Use the S938BXXSEDZL1 One UI 9 image.");
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/oneui/system/build.prop", parts);
    return !access(path, R_OK) || fail("Run tools/oneui.sh with the S938BXXSEDZL1 image and rebuild the Mac app before importing it.");
}

bool gsi_install(const char *image, const char *parts, const char *dir, const char *tmp, void (*progress)(double), char *error, unsigned error_size) {
    set_error(error, error_size);
    struct out o = {.root = -1, .progress = second_part}; struct ext4 f = {0}; struct sparse_src sparse = {0}; uint32_t magic = 0;
    show = progress;
    const int fd = image_open(image, tmp, first_part);
    if (fd < 0) return false;
    struct file_src file = file_src(fd); struct src *of = &file.s;
    bool ok = get(of, &magic, 4, 0);
    if (ok && magic == 0xed26ff3a) { ok = sparse_open(&sparse, of); of = &sparse.s; }
    o.total = of->size;
    const uint32_t system = ok && ext4_open(&f, of) ? ext4_find(&f, 2, "system") : 0;
    ok = ok && (system || fail("This is not a system image that can be used.")) && detect_oneui(&o, &f, system, parts) && out_open(&o, dir, true);
    ok = ok && extract(&o, &f, 2, "", skip_system, 0) && out_dir(&o, "/apex", 0755, 0, 0) && all_apexes(&o, &f, tmp) && put_parts(&o, parts) && fit(&o);
    if (ok && !described(&o, "/data", NULL)) ok = out_dir(&o, "/data", 0771, 1000, 1000);
    ok = out_close(&o, ok, dir);
    free(f.groups); free(sparse.p); close(fd);
    if (ok && progress) progress(1);
    return ok;
}
// What was compiled goes, too: it was for the ART that is replaced. The next start does it again.
bool gsi_update(const char *root, const char *parts, char *error, unsigned error_size) {
    set_error(error, error_size);
    struct out o = {.root = -1};
    bool ok = out_open(&o, root, false) && put_parts(&o, parts) && fit(&o) && out_remove(&o, "/system/framework/arm64") && out_remove(&o, "/system/framework/oat");
    return out_close(&o, ok, root);
}
bool gsi_fit(const char *root, char *error, unsigned error_size) {
    set_error(error, error_size);
    struct out o = {.root = -1};
    return out_close(&o, out_open(&o, root, false) && fit(&o), root);
}
bool gsi_wipe(const char *root, char *error, unsigned error_size) {
    set_error(error, error_size);
    struct out o = {.root = -1};
    return out_close(&o, out_open(&o, root, false) && out_remove(&o, "/data") && out_dir(&o, "/data", 0771, 1000, 1000), root);
}

// Magisk's commands. What starts it (image/overlay/vendor/etc/ios/root.sh) looks whether the first is there.
static const char *const commands[] = {"su", "magisk", "resetprop", "magiskpolicy", "supolicy"};
bool gsi_root(const char *root, bool on, char *error, unsigned error_size) {
    set_error(error, error_size);
    struct out o = {.root = -1};
    bool ok = out_open(&o, root, false);
    for (unsigned i = 0; ok && i < sizeof commands / sizeof *commands; i++) {
        char path[100], to[100];
        snprintf(path, sizeof path, "/system/bin/%s", commands[i]); snprintf(to, sizeof to, "/sbin/%s", commands[i]);
        ok = out_remove(&o, path) && (!on || out_text(&o, path, S_IFLNK | 0777, to, strlen(to)));
    }
    return out_close(&o, ok, root);
}
bool gsi_is_rooted(const char *root) {
    char path[1100]; snprintf(path, sizeof path, "%s/data/system/bin/su", root);
    return access(path, F_OK) == 0;
}
