// Libraries made for 4K pages, for a system with 16K pages (elfpack.c includes this).
//
// Two segments of such a file can share a 16K page, and one page cannot be both
// writable and signed code. So the writable segments move up to the next page
// of their own, by a multiple of 4K, and everything that refers to them follows:
// relocations, symbols, the dynamic section, and in the code the instructions
// that make addresses relative to the pc, and in the tables for exceptions the
// pointers that are. Code itself stays where it is. Segments that may share
// pages are joined. In the new file, offsets are equal to addresses.
//
// Compilers address data by its 4K page ("adrp") and the offset inside that,
// which is why this works on a finished library.

enum { PT_NULL_ = 0, PT_DYNAMIC_ = 2, PT_TLS_ = 7, SHT_SYMTAB_ = 2, SHF_ALLOC_ = 2, STT_TLS_ = 6 };
#define PT_GNU_RELRO_ 0x6474e552
#define UP(n, to) (((n) + (to) - 1) & ~(uint64_t) ((to) - 1))
#define DOWN(n, to) ((n) & ~(uint64_t) ((to) - 1))
#define MAX_LOADS 16

struct mover {
    const uint8_t *in; size_t in_size;
    uint8_t *out; uint64_t end;            // of what the segments have in the new file
    struct { uint64_t va, end, shift; } load[MAX_LOADS];
    int n;
    const char *why;
};

// Where an address of the old image is now. Those behind the end of a segment
// belong to it, as do "_end" and the like.
static uint64_t shift_of(const struct mover *m, uint64_t a) {
    int k = 0;
    for (int i = 1; i < m->n; i++) if (a >= DOWN(m->load[i].va, 4096)) k = i;
    return m->load[k].shift;
}
static uint64_t moved(const struct mover *m, uint64_t a) { return a + shift_of(m, a); }
// A place in the new file, for an address of the old image; NULL if the file has no such bytes.
static void *at(struct mover *m, uint64_t a, uint64_t n) {
    const uint64_t to = moved(m, a);
    if (to > m->end || n > m->end - to) { m->why = "a table outside the file"; return NULL; }
    return m->out + to;
}
static uint64_t get64(const void *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint32_t get32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void put64(void *p, uint64_t v) { memcpy(p, &v, 8); }
static void put32(void *p, uint32_t v) { memcpy(p, &v, 4); }

static void move_code(struct mover *m, uint64_t va, uint64_t size, const uint16_t *flags) {
    uint8_t *p = at(m, va, size);
    const uint64_t last = m->load[m->n - 1].end;
    for (uint64_t i = 0; p && i + 4 <= size; i += 4) {
        const uint32_t w = get32(p + i);
        const uint64_t pc = va + i;
        if (bits(w, 28, 24) == 0x10) {     // adr, adrp
            const bool page = bits(w, 31, 31);
            int64_t imm = sext((uint64_t) bits(w, 23, 5) << 2 | bits(w, 30, 29), 21);
            const uint64_t to = page ? DOWN(pc, 4096) + imm * 4096 : pc + imm;
            if (to > last || (!page && !(flags[i / 4] & (FL_FDE | FL_REACH)))) continue;    // no address: data between the code
            const uint64_t by = shift_of(m, to);
            if (!by) continue;
            imm += page ? by >> 12 : by;
            if (imm != sext(imm, 21)) { if (page) continue; m->why = "an address too far away"; return; }
            put32(p + i, (w & 0x9f00001fu) | (uint32_t) (imm & 3) << 29 | (uint32_t) (imm >> 2 & 0x7ffff) << 5);
        } else if (bits(w, 29, 27) == 3 && !bits(w, 25, 24) && (flags[i / 4] & (FL_FDE | FL_REACH))) {     // ldr, literal
            int64_t imm = sext(bits(w, 23, 5), 19);
            const uint64_t to = pc + imm * 4;
            if (to > last || !shift_of(m, to)) continue;
            imm += shift_of(m, to) / 4;
            if (imm != sext(imm, 19)) { m->why = "a literal too far away"; return; }
            put32(p + i, (w & ~(0x7ffffu << 5)) | (uint32_t) (imm & 0x7ffff) << 5);
        }
    }
}

// --- tables for exceptions

static int pointer_size(uint8_t enc) { switch (enc & 7) { case 2: return 2; case 3: return 4; } return 8; }
// The pointer at old address a. Returns where it points to, or 0.
static uint64_t move_pointer(struct mover *m, uint64_t a, uint8_t enc) {
    const int size = pointer_size(enc);
    uint8_t *p = at(m, a, size);
    if (enc == 0xff || !p || size == 2) return 0;
    int64_t v = size == 4 ? (enc & 8 ? (int64_t) (int32_t) get32(p) : (int64_t) get32(p)) : (int64_t) get64(p);
    if (!v || (enc & 0x70) != 0x10) return 0;                      // absolute ones have relocations
    const uint64_t to = a + v;
    v += shift_of(m, to) - shift_of(m, a);
    if (size == 4) put32(p, (uint32_t) v); else put64(p, v);
    return to;
}

static int64_t sleb(const uint8_t **p, const uint8_t *end) {
    int64_t v = 0; int s = 0;
    while (*p < end && s < 64) {
        const uint8_t b = *(*p)++;
        v |= (int64_t) (b & 0x7f) << s; s += 7;
        if (!(b & 0x80)) { if (s < 64 && b & 0x40) v |= -1ll << s; break; }
    }
    return v;
}
static uint64_t uleb_in(const uint8_t **p, const uint8_t *end) {
    uint64_t v = 0; int s = 0;
    while (*p < end && s < 64) { const uint8_t b = *(*p)++; v |= (uint64_t) (b & 0x7f) << s; s += 7; if (!(b & 0x80)) break; }
    return v;
}

// The types that a function catches: behind the last of its tables, numbered backwards.
static void move_lsda(struct mover *m, uint64_t a, uint64_t limit) {
    const uint8_t *start = at(m, a, 4), *p = start, *end = m->out + m->end;
    if (!p) { m->why = NULL; return; }
    const uint8_t base = *p++;
    if (base != 0xff) p += pointer_size(base);
    const uint8_t enc = *p++;
    if (enc == 0xff) return;
    const uint64_t tt = uleb_in(&p, end), types = a + (p - start) + tt;
    if (types > limit) return;
    p++;                                   // encoding of the call sites: uleb or 4 bytes
    const uint8_t cs = p[-1];
    const uint64_t length = uleb_in(&p, end);
    if (length > (uint64_t) (end - p)) return;
    const uint8_t *sites = p, *actions = p + length, *last = start + (types - a);
    int64_t most = 0;
    while (sites < actions) {
        for (int i = 0; i < 3; i++) if ((cs & 7) == 1) uleb_in(&sites, end); else sites += pointer_size(cs);
        uint64_t action = uleb_in(&sites, end);
        for (int guard = 0; action && guard < 1000; guard++) {
            const uint8_t *q = actions + action - 1;
            if (q >= last) break;
            const int64_t filter = sleb(&q, end);
            const uint8_t *next = q;
            const int64_t skip = sleb(&q, end);
            if (filter > most) most = filter;
            if (filter < 0)                // a list of types, in front of its end a zero
                for (const uint8_t *l = last - filter - 1; l < end; ) { const int64_t t = uleb_in(&l, end); if (!t) break; if (t > most) most = t; }
            if (!skip) break;
            action = next + skip - actions + 1;
        }
    }
    for (int64_t i = 1; i <= most && !m->why; i++) move_pointer(m, types - i * pointer_size(enc), enc);
}

static int by_u64(const void *a, const void *b) { const uint64_t x = *(uint64_t *) a, y = *(uint64_t *) b; return x < y ? -1 : x > y; }

static void move_frames(struct mover *m, uint64_t va, uint64_t size) {
    uint8_t *base = at(m, va, size), *end = base + size;
    struct buf lsdas = {0};
    for (uint8_t *p = base; base && p + 8 <= end; ) {
        const uint32_t len = get32(p);
        if (!len) { p += 4; continue; }
        if (len == 0xffffffff || len > (uint64_t) (end - p) - 4) break;
        uint8_t *id = p + 4, *next = id + len;
        const uint32_t up = get32(id);
        const uint8_t *cie = up ? id - up : p;
        if (cie < base || cie + 12 > end) break;
        const char *aug = (const char *) cie + 9;
        const uint8_t *q = cie + 9 + strnlen(aug, 8) + 1;
        uleb_in(&q, end); uleb_in(&q, end); q++;
        uint8_t code = 0, lsda = 0xff;
        if (*aug == 'z') {
            uleb_in(&q, end);
            for (const char *x = aug + 1; *x && q < end; x++) {
                if (*x == 'R') code = *q++;
                else if (*x == 'L') lsda = *q++;
                else if (*x == 'P') { const uint8_t e = *q++; if (!up) move_pointer(m, va + (q - base), e); q += pointer_size(e); }
            }
        }
        if (up && lsda != 0xff) {
            q = id + 4 + 2 * pointer_size(code);
            uleb_in(&q, end);
            const uint64_t to = move_pointer(m, va + (q - base), lsda);
            if (to) put(&lsdas, &to, 8);
        }
        p = next;
    }
    // The linker lets functions that are the same share one.
    uint64_t *l = (void *) lsdas.p;
    const size_t n = lsdas.n / 8;
    if (n) qsort(l, n, 8, by_u64);
    for (size_t i = 0; i < n && !m->why; i++) if (!i || l[i] != l[i - 1]) move_lsda(m, l[i], m->load[m->n - 1].end);
    free(lsdas.p);
}

// --- relocations

struct rela { uint64_t offset, info; int64_t addend; };
static void move_rela(struct mover *m, struct rela *r) {
    r->offset = moved(m, r->offset);
    const uint32_t type = (uint32_t) r->info;
    if (type == 1027 || type == 1032 || (type == 257 && !(r->info >> 32))) r->addend = moved(m, r->addend);     // RELATIVE, IRELATIVE, ABS64
}

static bool unpack_rela(struct mover *m, const uint8_t *p, uint64_t size, struct buf *out) {
    const uint8_t *end = p + size;
    if (size < 6 || memcmp(p, "APS2", 4)) return false;
    p += 4;
    const uint64_t count = sleb(&p, end);
    if (count > 1u << 28) return false;
    struct rela r = {.offset = sleb(&p, end)};
    for (uint64_t done = 0; done < count; ) {
        const uint64_t n = sleb(&p, end), flags = sleb(&p, end);
        if (!n || n > count - done || p >= end) return false;
        const int64_t step = flags & 2 ? sleb(&p, end) : 0;
        if (flags & 1) r.info = sleb(&p, end);
        if ((flags & 8) && (flags & 4)) r.addend += sleb(&p, end);
        if (!(flags & 8)) r.addend = 0;
        for (uint64_t i = 0; i < n; i++, done++) {
            r.offset += flags & 2 ? step : sleb(&p, end);
            if (!(flags & 1)) r.info = sleb(&p, end);
            if ((flags & 8) && !(flags & 4)) r.addend += sleb(&p, end);
            struct rela x = r;
            move_rela(m, &x);
            put(out, &x, sizeof x);
        }
    }
    return true;
}

static void move_relr(struct mover *m, uint64_t va, uint64_t size) {
    uint8_t *p = at(m, va, size);
    uint64_t where = 0;
    #define VALUE(a) do { uint8_t *v = at(m, a, 8); if (!v) return; put64(v, moved(m, get64(v))); } while (0)
    for (uint64_t i = 0; p && i + 8 <= size; i += 8) {
        const uint64_t e = get64(p + i);
        if (!(e & 1)) { put64(p + i, moved(m, e)); VALUE(e); where = e + 8; continue; }
        for (int b = 0; b < 63; b++) if (e >> (b + 1) & 1) VALUE(where + b * 8);
        where += 63 * 8;
    }
    #undef VALUE
}

static bool is_address(uint64_t tag) {     // of the dynamic section
    static const uint32_t tags[] = {3, 4, 5, 6, 7, 12, 13, 17, 23, 25, 26, 32, 36, 0x6ffffef5, 0x6ffffff0, 0x6ffffffc, 0x6ffffffe, 0x6000000f, 0x60000011, 0x6fffe000};
    for (unsigned i = 0; i < sizeof tags / sizeof *tags; i++) if (tag == tags[i]) return true;
    return false;
}

// --- the file

static bool needs_moving(const uint8_t *file, size_t size) {
    const Elf64_Ehdr *eh = (const void *) file;
    if (size < sizeof *eh || memcmp(file, ELFMAG, 4) || file[4] != ELFCLASS64 || eh->e_machine != EM_AARCH64 || eh->e_type != ET_DYN || !headers_ok(file, size)) return false;
    const Elf64_Phdr *ph = (const void *) (file + eh->e_phoff);
    uint64_t end = 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD || !ph[i].p_memsz) continue;
        if ((ph[i].p_vaddr - ph[i].p_offset) % NP_PAGE || (end && DOWN(ph[i].p_vaddr, NP_PAGE) < end)) return true;
        end = UP(ph[i].p_vaddr + ph[i].p_memsz, NP_PAGE);
    }
    return false;
}

// Makes the new file. Returns what is in the way, or NULL.
static const char *move_image(const uint8_t *file, size_t size, struct buf *result) {
    const Elf64_Ehdr *eh = (const void *) file;
    const Elf64_Phdr *ph = (const void *) (file + eh->e_phoff);
    const Elf64_Shdr *sh = (const void *) (file + eh->e_shoff);
    if (!eh->e_shnum) return "no sections";
    struct mover m = {.in = file, .in_size = size};
    struct { uint64_t va, filled, end; uint32_t flags; } group[MAX_LOADS] = {0};
    int ngroup = 0;
    uint64_t shift = 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD || !ph[i].p_memsz) continue;
        if (m.n == MAX_LOADS) return "too many segments";
        uint64_t va = ph[i].p_vaddr + shift;
        const uint32_t flags = ph[i].p_flags;
        if (!m.n && (ph[i].p_vaddr || ph[i].p_offset)) return "it does not begin at 0";
        if (m.n && ph[i].p_vaddr < m.load[m.n - 1].end) return "segments out of order";
        const int g = ngroup - 1;
        if (ngroup && DOWN(va, NP_PAGE) < UP(group[g].end, NP_PAGE)) {
            if (((group[g].flags | flags) & (PF_W | PF_X)) == (PF_W | PF_X)) {
                if (DOWN(va, 4096) < group[g].end) return "segments share a 4K page";
                const uint64_t by = UP(group[g].end, NP_PAGE) - DOWN(va, 4096);
                shift += by; va += by;
            } else {
                group[g].filled = va + ph[i].p_filesz; group[g].end = va + ph[i].p_memsz; group[g].flags |= flags;
                goto next;
            }
        }
        group[ngroup].va = va; group[ngroup].filled = va + ph[i].p_filesz; group[ngroup].end = va + ph[i].p_memsz; group[ngroup++].flags = flags;
    next:
        if ((flags & PF_X) && shift) return "code behind the data";
        m.load[m.n].va = ph[i].p_vaddr; m.load[m.n].end = ph[i].p_vaddr + ph[i].p_memsz; m.load[m.n++].shift = shift;
    }
    if (!ngroup) return "no segments";
    m.end = group[ngroup - 1].filled;
    if (m.end > size + (64u << 20)) return "too much empty space";
    m.out = calloc(1, m.end + 16);
    if (!m.out) return "no memory";
    for (int i = 0; i < eh->e_phnum; i++)
        if (ph[i].p_type == PT_LOAD && ph[i].p_filesz) memcpy(m.out + moved(&m, ph[i].p_vaddr), file + ph[i].p_offset, ph[i].p_filesz);

    // Relocations, by way of the dynamic section.
    struct buf rela = {0};
    const uint64_t extra = UP(group[ngroup - 1].end, NP_PAGE);     // a segment for them, if they have to be unpacked
    for (int i = 0; i < eh->e_phnum && !m.why; i++) {
        if (ph[i].p_type != PT_DYNAMIC_) continue;
        uint64_t *d = at(&m, ph[i].p_vaddr, ph[i].p_filesz), n = ph[i].p_filesz / 16, v[12] = {0};
        enum { RELA, RELASZ, JMPREL, PLTRELSZ, RELR, RELRSZ, ARELR, ARELRSZ, ARELA, ARELASZ };
        static const uint32_t tags[] = {7, 8, 23, 2, 36, 35, 0x6fffe000, 0x6fffe001, 0x60000011, 0x60000012};
        if (!d) break;
        for (uint64_t k = 0; k < n && d[2 * k]; k++) for (int t = 0; t < 10; t++) if (d[2 * k] == tags[t]) v[t] = d[2 * k + 1];
        struct rela *r = v[RELA] ? at(&m, v[RELA], v[RELASZ]) : NULL;
        for (uint64_t k = 0; r && k < v[RELASZ] / sizeof *r; k++) move_rela(&m, &r[k]);
        r = v[JMPREL] ? at(&m, v[JMPREL], v[PLTRELSZ]) : NULL;
        for (uint64_t k = 0; r && k < v[PLTRELSZ] / sizeof *r; k++) move_rela(&m, &r[k]);
        if (v[RELR]) move_relr(&m, v[RELR], v[RELRSZ]);
        if (v[ARELR]) move_relr(&m, v[ARELR], v[ARELRSZ]);
        if (v[ARELA]) {
            const uint8_t *packed = at(&m, v[ARELA], v[ARELASZ]);
            if (v[RELA]) m.why = "two tables of relocations";
            else if (packed && !unpack_rela(&m, packed, v[ARELASZ], &rela)) m.why = "damaged relocations";
        }
        for (uint64_t k = 0; k < n && d[2 * k]; k++) {
            if (is_address(d[2 * k])) d[2 * k + 1] = moved(&m, d[2 * k + 1]);
            if (d[2 * k] == tags[ARELA]) { d[2 * k] = tags[RELA]; d[2 * k + 1] = extra; }
            if (d[2 * k] == tags[ARELASZ]) { d[2 * k] = tags[RELASZ]; d[2 * k + 1] = rela.n; }
        }
    }

    // Code, for which we need to know what of it is.
    for (int i = 0; i < eh->e_shnum && !m.why; i++) {
        if (!(sh[i].sh_flags & SHF_EXECINSTR) || sh[i].sh_type != SHT_PROGBITS || !sh[i].sh_size) continue;
        struct img c = {.file = file, .size = size, .eh = eh, .ph = ph, .sh = sh, .text_va = sh[i].sh_addr, .text_end = sh[i].sh_addr + DOWN(sh[i].sh_size, 4)};
        const size_t n = (c.text_end - c.text_va) / 4;
        c.flags = malloc(n * sizeof *c.flags + 2);
        for (size_t k = 0; k < n; k++) c.flags[k] = FL_EXEC;
        const char *names = (const char *) file + sh[eh->e_shstrndx].sh_offset;
        for (int k = 0; k < eh->e_shnum; k++) {
            if (sh[k].sh_type == SHT_DYNSYM) {
                const Elf64_Sym *y = (const void *) (file + sh[k].sh_offset);
                for (size_t s = 0; s < sh[k].sh_size / sizeof *y; s++)
                    if ((y[s].st_info & 15) == STT_FUNC && y[s].st_value >= c.text_va && y[s].st_value < c.text_end) c.flags[(y[s].st_value - c.text_va) / 4] |= FL_LEADER;
            }
            if (sh[k].sh_name < sh[eh->e_shstrndx].sh_size && !strcmp(names + sh[k].sh_name, ".eh_frame") && sh[k].sh_type != SHT_NOBITS) mark_fdes(&c, &sh[k]);
        }
        mark_reachable(&c, (const uint32_t *) (file + sh[i].sh_offset), n);
        move_code(&m, c.text_va, n * 4, c.flags);
        free(c.flags);
    }

    // Sections: symbols, frames, and all their places. Those that are not in memory follow the rest.
    struct buf out = {.p = m.out, .n = m.end, .cap = m.end};
    static const uint8_t zero[NP_PAGE];
    #define PAD(to) do { const uint64_t missing = UP(out.n, to) - out.n; put(&out, zero, missing); } while (0)
    Elf64_Shdr *ns = malloc(eh->e_shnum * sizeof *ns);
    memcpy(ns, sh, eh->e_shnum * sizeof *ns);
    for (int i = 0; i < eh->e_shnum && !m.why; i++) {
        const char *name = sh[i].sh_name < sh[eh->e_shstrndx].sh_size ? (const char *) file + sh[eh->e_shstrndx].sh_offset + sh[i].sh_name : "";
        if ((sh[i].sh_flags & SHF_ALLOC_) && sh[i].sh_type != SHT_NOBITS && !strcmp(name, ".eh_frame")) move_frames(&m, sh[i].sh_addr, sh[i].sh_size);
    }
    for (int i = 0; i < eh->e_shnum && !m.why; i++) {
        uint8_t *symbols = NULL;
        if (sh[i].sh_flags & SHF_ALLOC_) {
            ns[i].sh_offset = ns[i].sh_addr = moved(&m, sh[i].sh_addr);
            if (sh[i].sh_type == SHT_DYNSYM) symbols = at(&m, sh[i].sh_addr, sh[i].sh_size);
        } else if (sh[i].sh_type && sh[i].sh_type != SHT_NOBITS) {
            PAD(16);
            ns[i].sh_offset = out.n;
            put(&out, file + sh[i].sh_offset, sh[i].sh_size);
            if (sh[i].sh_type == SHT_SYMTAB_) symbols = out.p + ns[i].sh_offset;
        }
        Elf64_Sym *y = (void *) symbols;
        for (size_t k = 0; y && k < sh[i].sh_size / sizeof *y; k++)
            if (y[k].st_shndx && (y[k].st_info & 15) != STT_TLS_ && y[k].st_value) y[k].st_value = moved(&m, y[k].st_value);
        m.out = out.p;                     // it can have moved
    }

    if (rela.n) { PAD(NP_PAGE); }
    const uint64_t rela_off = out.n;
    put(&out, rela.p, rela.n);
    PAD(16);
    Elf64_Ehdr *ne = (void *) out.p;
    ne->e_shoff = out.n;
    if (eh->e_entry) ne->e_entry = moved(&m, eh->e_entry);
    put(&out, ns, eh->e_shnum * sizeof *ns);
    Elf64_Phdr *np = (void *) (out.p + eh->e_phoff);
    int g = 0, spare = -1;
    for (int i = 0; i < eh->e_phnum; i++) {
        Elf64_Phdr *p = &np[i];
        if (p->p_type == PT_LOAD) {
            if (g < ngroup) {
                *p = (Elf64_Phdr) {PT_LOAD, group[g].flags, group[g].va, group[g].va, group[g].va, group[g].filled - group[g].va, group[g].end - group[g].va, NP_PAGE};
                g++;
            } else if (rela.n && g == ngroup) {
                *p = (Elf64_Phdr) {PT_LOAD, PF_R, rela_off, extra, extra, rela.n, rela.n, NP_PAGE};
                g++;
            } else *p = (Elf64_Phdr) {.p_type = PT_NULL_};
        } else if (p->p_type == PT_GNU_RELRO_) {       // it ends in the middle of a page
            *p = (Elf64_Phdr) {.p_type = PT_NULL_}; spare = i;
        } else if (p->p_type != PT_GNU_STACK && p->p_type != PT_NULL_) p->p_offset = p->p_vaddr = p->p_paddr = moved(&m, p->p_vaddr);
    }
    if (rela.n && g == ngroup) {           // loads are sorted: it has to be the last one
        int last = 0;
        for (int i = 0; i < eh->e_phnum; i++) if (np[i].p_type == PT_LOAD) last = i;
        if (spare < 0) m.why = "no room for a segment";
        else {
            if (spare < last) { memmove(&np[spare], &np[spare + 1], (last - spare) * sizeof *np); spare = last; }
            np[spare] = (Elf64_Phdr) {PT_LOAD, PF_R, rela_off, extra, extra, rela.n, rela.n, NP_PAGE};
        }
    }
    #undef PAD
    free(ns); free(rela.p);
    if (m.why) { free(out.p); return m.why; }
    *result = out;
    return NULL;
}
