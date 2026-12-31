// mkarchive ROOT OUT: pack a directory (data/ and meta.db) into the format of
// app/Archive.h. mkarchive -x ARCHIVE DIR [PATH] unpacks one, or one file of it. mkarchive -u ARCHIVE ROOT
// replaces or adds the files that are in ROOT; their folders have to be in the archive (tools/update.sh).
#include <compression.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <fts.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../app/Archive.h"

#define BLOCK (4 << 20)
struct buf { char *p; size_t n, cap; };
static void put(struct buf *b, const void *d, size_t n) {
    if (b->n + n > b->cap) { b->cap = (b->n + n) * 2; b->p = realloc(b->p, b->cap); if (!b->p) abort(); }
    memcpy(b->p + b->n, d, n); b->n += n;
}
struct piece { uint32_t file; uint64_t off; uint32_t size; };
struct file { char *path; uint64_t size, ino; };
static struct file *files; static size_t nfile, capfile;
static int by_ino(const void *a, const void *b) {
    const struct file *x = a, *y = b;
    return x->ino != y->ino ? (x->ino < y->ino ? -1 : 1) : strcmp(x->path, y->path);
}
// Similar files together compress better: by extension, then path.
static int by_kind(const void *a, const void *b) {
    const struct file *x = a, *y = b;
    const char *s = strrchr(x->path, '/'), *t = strrchr(y->path, '/');
    s = s ? strrchr(s, '.') : NULL; t = t ? strrchr(t, '.') : NULL;
    int c = strcmp(s ? s : "", t ? t : "");
    return c ? c : strcmp(x->path, y->path);
}
static void show(double p) { fprintf(stderr, "\r%3.0f%%", p * 100); }

static const char *only;
static bool leads(const char *a, const char *b) { const size_t n = strlen(a); return !strncmp(a, b, n) && (!b[n] || b[n] == '/'); }
static bool wanted(const char *path) { return leads(path, only) || leads(only, path); }

static int update(const char *archive, const char *root) {
    const int fd = open(archive, O_RDWR);
    struct stat st; struct archive_header h;
    if (fd < 0 || fstat(fd, &st) || pread(fd, &h, sizeof h, 0) != sizeof h || h.magic != ARCHIVE_MAGIC) { perror(archive); return 1; }
    const uint8_t *map = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) { perror(archive); return 1; }
    char *tables = malloc(h.tables_raw + 1); tables[h.tables_raw] = 0;
    if (compression_decode_buffer((uint8_t *) tables, h.tables_raw, map + h.tables_off, h.tables_size, NULL, COMPRESSION_LZFSE) != h.tables_raw) { fprintf(stderr, "damaged\n"); return 1; }
    char *roots[] = {(char *) root, NULL};
    const size_t skip = strlen(root) + 1;
    struct archive_block *blocks = malloc((h.nblock + 4096) * sizeof *blocks);
    memcpy(blocks, map + h.blocks_off, h.nblock * sizeof *blocks);
    const uint32_t old = h.nblock;
    off_t at = (st.st_size + 7) & ~7;
    uint8_t *raw = malloc(BLOCK), *packed = malloc(BLOCK + BLOCK / 8);
    FTS *f = fts_open(roots, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
    for (FTSENT *e; (e = fts_read(f)); ) {
        if (e->fts_info != FTS_F) continue;
        const char *path = e->fts_path + skip, *p = tables;
        bool folder = !strchr(path, '/');
        for (uint32_t i = 0; i < h.ndir; i++, p += strlen(p) + 1) folder |= strrchr(path, '/') && strlen(p) == (size_t) (strrchr(path, '/') - path) && !strncmp(p, path, strlen(p));
        for (uint32_t i = 0; i < 2 * h.nlink; i++, p += strlen(p) + 1) if (!strcmp(p, path)) { fprintf(stderr, "%s has links\n", path); return 1; }
        if (!folder) { fprintf(stderr, "no folder for %s\n", path); return 1; }
        files = realloc(files, (nfile + 1) * sizeof *files);
        files[nfile++] = (struct file) {strdup(path), e->fts_statp->st_size, 0};
    }
    fts_close(f);
    #define BLOCK_OUT(b) do { const size_t c = compression_encode_buffer(packed, BLOCK + BLOCK / 8, raw, r, NULL, COMPRESSION_LZFSE); \
        if (!c || pwrite(fd, packed, c, at) != (ssize_t) c) { perror("write"); return 1; } blocks[b] = (struct archive_block) {at, (uint32_t) c, (uint32_t) r}; at += c; } while (0)
    // Out of the blocks where they were ...
    for (uint32_t b = 0; b < old; b++) {
        const size_t n = blocks[b].raw; size_t r = 0; bool changed = false;
        if (n > BLOCK || compression_decode_buffer(raw, n, map + blocks[b].off, blocks[b].size, NULL, COMPRESSION_LZFSE) != n) { fprintf(stderr, "damaged\n"); return 1; }
        for (size_t i = 0; i < n; ) {
            struct archive_record rec; memcpy(&rec, raw + i, sizeof rec);
            const size_t length = sizeof rec + rec.path_len + rec.size; bool drop = false;
            for (size_t k = 0; k < nfile; k++) drop |= strlen(files[k].path) == rec.path_len && !memcmp(raw + i + sizeof rec, files[k].path, rec.path_len);
            if (!drop) { memmove(raw + r, raw + i, length); r += length; } else changed = true;
            i += length;
        }
        if (changed && r) BLOCK_OUT(b);
        else if (changed) blocks[b].raw = 0;
    }
    h.nblock = 0;
    for (uint32_t b = 0; b < old; b++) if (blocks[b].raw) blocks[h.nblock++] = blocks[b];
    // ... and into new ones.
    for (size_t k = 0; k < nfile; k++) {
        char full[4096]; snprintf(full, sizeof full, "%s/%s", root, files[k].path);
        const int in = open(full, O_RDONLY); uint64_t off = 0;
        do {
            const size_t room = BLOCK - sizeof(struct archive_record) - strlen(files[k].path);
            struct archive_record rec = {off, files[k].size, (uint32_t) (files[k].size - off < room ? files[k].size - off : room), (uint16_t) strlen(files[k].path), 0};
            size_t r = sizeof rec; memcpy(raw, &rec, r);
            memcpy(raw + r, files[k].path, rec.path_len); r += rec.path_len;
            if (in < 0 || pread(in, raw + r, rec.size, off) != (ssize_t) rec.size) { perror(full); return 1; }
            r += rec.size; off += rec.size;
            if (h.nblock == old + 4096) { fprintf(stderr, "too much\n"); return 1; }
            BLOCK_OUT(h.nblock); h.nblock++;
        } while (off < files[k].size);
        close(in);
        printf("%s\n", files[k].path);
    }
    h.total_raw = 0;
    for (uint32_t b = 0; b < h.nblock; b++) h.total_raw += blocks[b].raw;
    at = (at + 7) & ~7; h.blocks_off = at;
    if (pwrite(fd, blocks, h.nblock * sizeof *blocks, at) < 0 || pwrite(fd, &h, sizeof h, 0) < 0 || close(fd)) { perror("write"); return 1; }
    return 0;
}

int main(int argc, char **argv) {
    if ((argc == 4 || argc == 5) && !strcmp(argv[1], "-x")) {
        char error[256];
        only = argv[4];
        if (archive_unpack(argv[2], argv[3], only ? wanted : NULL, show, error, sizeof error)) { fputc('\n', stderr); return 0; }
        fprintf(stderr, "\n%s\n", error); return 1;
    }
    if (argc == 4 && !strcmp(argv[1], "-u")) return update(argv[2], argv[3]);
    if (argc != 3) { fprintf(stderr, "usage: mkarchive ROOT OUT | -x ARCHIVE DIR [PATH] | -u ARCHIVE ROOT\n"); return 2; }
    struct buf tables = {0}, links = {0};
    struct archive_header h = {.magic = ARCHIVE_MAGIC};
    char *roots[] = {argv[1], NULL};
    size_t skip = strlen(argv[1]) + 1;
    FTS *f = fts_open(roots, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
    for (FTSENT *e; (e = fts_read(f)); ) {
        if (e->fts_level == 0) continue;
        const char *path = e->fts_path + skip;
        if (e->fts_info == FTS_D) { put(&tables, path, strlen(path) + 1); h.ndir++; continue; }
        if (e->fts_info == FTS_DP) continue;
        if (e->fts_info != FTS_F) { fprintf(stderr, "unexpected kind of file: %s\n", e->fts_path); return 1; }
        if (nfile == capfile) files = realloc(files, (capfile = capfile ? capfile * 2 : 1024) * sizeof *files);
        files[nfile++] = (struct file) {strdup(path), e->fts_statp->st_size, e->fts_statp->st_ino};
    }
    fts_close(f);
    qsort(files, nfile, sizeof *files, by_ino);
    size_t n = 0;
    for (size_t i = 0; i < nfile; i++) {
        if (n && files[n - 1].ino == files[i].ino) {
            put(&links, files[n - 1].path, strlen(files[n - 1].path) + 1);
            put(&links, files[i].path, strlen(files[i].path) + 1);
            h.nlink++;
        } else files[n++] = files[i];
    }
    nfile = n;
    qsort(files, nfile, sizeof *files, by_kind);
    put(&tables, links.p ? links.p : "", links.n);

    // Cut into blocks.
    struct piece *pieces = NULL; size_t npiece = 0, cappiece = 0;
    size_t *first = NULL, capblock = 0, used = 0;
    for (uint32_t i = 0; i < nfile; i++) {
        uint64_t off = 0;
        do {
            size_t head = sizeof(struct archive_record) + strlen(files[i].path);
            if (!h.nblock || used + head + 4096 > BLOCK) {
                if (h.nblock + 1 >= capblock) first = realloc(first, (capblock = capblock ? capblock * 2 : 256) * sizeof *first);
                first[h.nblock++] = npiece; used = 0;
            }
            uint64_t size = files[i].size - off;
            if (size > BLOCK - used - head) size = BLOCK - used - head;
            if (npiece == cappiece) pieces = realloc(pieces, (cappiece = cappiece ? cappiece * 2 : 4096) * sizeof *pieces);
            pieces[npiece++] = (struct piece) {i, off, (uint32_t) size};
            used += head + size; off += size;
        } while (off < files[i].size);
    }
    first[h.nblock] = npiece;

    int out = open(argv[2], O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) { perror(argv[2]); return 1; }
    struct archive_block *blocks = calloc(h.nblock, sizeof *blocks);
    __block off_t at = 16384;
    dispatch_queue_t order = dispatch_queue_create("order", NULL);
    dispatch_apply(h.nblock, DISPATCH_APPLY_AUTO, ^(size_t b) {
        uint8_t *raw = malloc(BLOCK), *packed = malloc(BLOCK + BLOCK / 8);
        size_t r = 0;
        for (size_t k = first[b]; k < first[b + 1]; k++) {
            struct file *file = &files[pieces[k].file];
            struct archive_record rec = {pieces[k].off, file->size, pieces[k].size, (uint16_t) strlen(file->path), 0};
            memcpy(raw + r, &rec, sizeof rec); r += sizeof rec;
            memcpy(raw + r, file->path, rec.path_len); r += rec.path_len;
            char full[4096]; snprintf(full, sizeof full, "%s/%s", argv[1], file->path);
            int fd = open(full, O_RDONLY);
            if (fd < 0 || pread(fd, raw + r, rec.size, rec.file_off) != (ssize_t) rec.size) { perror(full); exit(1); }
            close(fd);
            r += rec.size;
        }
        size_t c = compression_encode_buffer(packed, BLOCK + BLOCK / 8, raw, r, NULL, COMPRESSION_LZFSE);
        if (!c) { fprintf(stderr, "compression failed\n"); exit(1); }
        __block off_t where;
        dispatch_sync(order, ^{ where = at; at += c; });
        if (pwrite(out, packed, c, where) != (ssize_t) c) { perror("write"); exit(1); }
        blocks[b] = (struct archive_block) {where, (uint32_t) c, (uint32_t) r};
        free(raw); free(packed);
    });
    for (uint32_t b = 0; b < h.nblock; b++) h.total_raw += blocks[b].raw;
    uint8_t *packed = malloc(tables.n + 65536);
    h.tables_raw = tables.n;
    h.tables_size = compression_encode_buffer(packed, tables.n + 65536, (uint8_t *) tables.p, tables.n, NULL, COMPRESSION_LZFSE);
    h.tables_off = at; pwrite(out, packed, h.tables_size, at); at += h.tables_size;
    at = (at + 7) & ~7;
    h.blocks_off = at; pwrite(out, blocks, h.nblock * sizeof *blocks, at);
    pwrite(out, &h, sizeof h, 0);
    if (close(out) < 0) { perror("close"); return 1; }
    printf("%zu files, %u folders, %u links; %.0f MB in %.0f MB\n", nfile, h.ndir, h.nlink, h.total_raw / 1e6, (at + h.nblock * sizeof *blocks) / 1e6);
    return 0;
}
