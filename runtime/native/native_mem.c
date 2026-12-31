#include <TargetConditionals.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <mach/mach.h>
#include "debug.h"
#include "kernel/calls.h"
#include "kernel/elf.h"
#include "kernel/errno.h"
#include "kernel/task.h"
#include "kernel/vdso.h"
#include "fs/fd.h"
#include "asbestos/asbestos.h"
#include "native/native.h"
#include "native/native_mem.h"
#include "gpu/gpu.h"

#define HOST_PAGES (NP_PAGE / PAGE_SIZE)
#define HOST_ROUND(pages) (((pages) + HOST_PAGES - 1) & ~(pages_t) (HOST_PAGES - 1))
#define ADDR(page) ((uint64_t) (page) << PAGE_BITS)

// Who gave back or replaced which addresses last, for the report of a crash: all processes and the app
// itself share them, so one that takes what is not its own shows somewhere else.
static struct change { uint64_t at, size; int pid, line; } history[4096];
static _Atomic unsigned nhistory;
static void remember(const void *at, uint64_t size, int line) {
    history[nhistory++ % 4096] = (struct change) {(uintptr_t) at, size, current ? current->pid : 0, line};
}
#define taking(page, size) (remember((void *) ADDR(page), size, __LINE__), (void *) ADDR(page))
#define munmap(at, size) (remember(at, size, __LINE__), munmap(at, size))
void nmem_history(uint64_t at) {
    vm_address_t next = at; vm_size_t len = 0; vm_region_basic_info_data_64_t info; mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64; mach_port_t object = MACH_PORT_NULL;
    if (vm_region_64(mach_task_self(), &next, &len, VM_REGION_BASIC_INFO_64, (vm_region_info_t) &info, &count, &object) == KERN_SUCCESS)
        printk("FAULT_HOST %#llx: region %#lx+%#lx protection %d\n", (unsigned long long) at, next, len, info.protection);
    for (unsigned n = nhistory, i = n > 4096 ? n - 4096 : 0; i < n; i++) {
        const struct change *c = &history[i % 4096];
        if (at >= c->at && at < c->at + c->size) printk("FAULT_HOST changed %u ago: %#llx+%#llx by %d, line %d\n", n - i, (unsigned long long) c->at, (unsigned long long) c->size, c->pid, c->line);
    }
}

struct vma {
    page_t start, end;
    struct data *data;
    size_t offset;
    unsigned flags;
};
struct module { const struct np_mod *mod; uint64_t base; };

struct nmem {
    struct vma *v; size_t n, cap;
    size_t last;                           // index hint
    page_t pend, pend_end;                 // reserved by find_hole, not mapped yet
    page_t brk, brk_end;                   // stays reserved while unmapped
    struct module *mods; size_t nmods, modcap;
    _Atomic uint16_t mod_hint[64];         // by address: where in mods it was last found
    struct paper { page_t start, end; } *paper; size_t npaper;
    page_t slot, slot_end;                 // the range of the pool below that it has; stays reserved while unmapped
    struct { const struct np_mod *mod; page_t start; pages_t pages; } expect;   // the next library
    bool makes_code;                       // in what it writes
    page_t tail, tail_end;                 // was reserved for its alignment, but on paper only
};

int nmem_init(struct mem *mem) {
    mem->nm = calloc(1, sizeof *mem->nm);
    if (!mem->nm) return _ENOMEM;
    mem->page_size = NP_PAGE;
    return 0;
}

static size_t vfind(struct nmem *nm, page_t page);

// ---- signed code -------------------------------------------------------------
//
// iOS never lets go of an address where signed code was mapped: after munmap the
// place stays taken, and nothing can be mapped over it, until the app ends. So
// code stays where it is when its process ends, and the next process that loads
// the same library gets it at the same address: an image is the range of a
// library, which keeps its place. The ranges for Java heaps keep the code in
// them too: that of the boot image is at the same distance from the start in all.
// All this is the same on macOS, which does let go of code, to have it tested.
struct code { page_t start, end; const struct np_mod *mod; uint64_t base; char name[40]; int pid; };
static struct code *codes; static size_t ncodes, codes_cap;       // by address
static struct image { page_t start, end; const struct np_mod *mod; struct nmem *owner; } *images;
static size_t nimages, images_cap;                                // by address
static uint8_t *code_map;                  // one byte per host page
static __thread const char *code_name = "";     // of the file, for the log
static bool steady = true;                 // the linker puts a library where we want it
static pthread_mutex_t code_lock = PTHREAD_MUTEX_INITIALIZER;

static bool code_at(page_t page) { return code_map && ADDR(page) >> NATIVE_VA_BITS == 0 && code_map[page / HOST_PAGES]; }
// The end of the piece that starts at page, all code or all something else.
static page_t code_piece(page_t page, page_t end, bool *code) {
    if (!code_map) { *code = false; return end; }
    const uint8_t kind = code_map[page / HOST_PAGES];
    size_t at = page / HOST_PAGES, last = (end + HOST_PAGES - 1) / HOST_PAGES;
    *code = kind;
    while (at < last && code_map[at] == kind) at++;
    const page_t next = at * HOST_PAGES;
    return next < end ? next : end;
}
static bool any_code(page_t start, page_t end) {
    bool code;
    return code_piece(start, end, &code) != end || code;
}
#define FIRST_AFTER(list, n, page) ({ size_t lo_ = 0, hi_ = n; while (lo_ < hi_) { size_t mid_ = (lo_ + hi_) / 2; if (list[mid_].end > (page)) hi_ = mid_; else lo_ = mid_ + 1; } lo_; })
#define INSERT(list, n, cap, ...) ({ \
    if (n == cap) { cap = cap ? cap * 2 : 256; list = realloc(list, cap * sizeof *list); if (!list) die("no memory for the list of code"); } \
    typeof(*list) new_ = __VA_ARGS__; size_t at_ = FIRST_AFTER(list, n, new_.start); \
    memmove(list + at_ + 1, list + at_, (n - at_) * sizeof *list); list[at_] = new_; n++; })

// Is all code in the range that of this module at this address?
static bool code_is(page_t start, page_t end, const struct np_mod *mod, uint64_t base) {
    if (!any_code(start, end)) return true;
    bool same = true;
    pthread_mutex_lock(&code_lock);
    for (size_t i = FIRST_AFTER(codes, ncodes, start); i < ncodes && codes[i].start < end; i++) same &= codes[i].mod == mod && codes[i].base == base;
    pthread_mutex_unlock(&code_lock);
    return same;
}
static void code_add(page_t start, page_t end, const struct np_mod *mod, uint64_t base) {
    if (start == end) return;
    if (ncodes == codes_cap) die("too many pieces of code");
    INSERT(codes, ncodes, codes_cap, (struct code) {start, end, mod, base, "", current ? current->tgid : 0});
    const size_t k = strlen(code_name);
    snprintf(codes[FIRST_AFTER(codes, ncodes, start)].name, sizeof codes->name, "%s", k > 39 ? code_name + k - 39 : code_name);
    memset(code_map + start / HOST_PAGES, 1, (end - start) / HOST_PAGES);
}
static void in_the_way(struct mem *mem, page_t start, page_t end, int line) {
    pthread_mutex_lock(&code_lock);
    size_t i = FIRST_AFTER(codes, ncodes, start);
    if (i < ncodes) printk("CODE: %s (%d) wants %#llx+%#llx (window +%#llx) line %d; there is %s by %d at %#llx, base window +%#llx\n", current->comm, current->tgid, (unsigned long long) ADDR(start), (unsigned long long) ADDR(end - start),
        (unsigned long long) ADDR(start - mem->nm->slot), line, codes[i].name, codes[i].pid, (unsigned long long) ADDR(codes[i].start), (unsigned long long) (codes[i].base - ADDR(mem->nm->slot)));
    pthread_mutex_unlock(&code_lock);
}
// Map the code of a module, or take what is still there.
static int place_code(const struct np_mod *m, uint64_t base) {
    const page_t text = PAGE(base + m->text_start), text_end = PAGE(base + m->text_end), stubs = PAGE(base + m->stub_start), stubs_end = PAGE(base + m->stub_end);
    if (code_at(text)) { native_claim_text(m, base); return 0; }
    if (native_map_text(m, base) < 0) return -1;
    pthread_mutex_lock(&code_lock);
    if (!code_map) {
        void *p = mmap(NULL, 1ull << (NATIVE_VA_BITS - NATIVE_PAGE_BITS), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED) die("no memory for the map of code");
        // Growing it needs a new piece of the address space, just when that is full.
        enum { MOST = 1 << 17 };
        void *list = mmap(NULL, MOST * sizeof *codes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (list == MAP_FAILED) die("no memory for the list of code");
        codes = list; codes_cap = MOST;
        __atomic_store_n(&code_map, p, __ATOMIC_RELEASE);
    }
    code_add(text, text_end, m, base); code_add(stubs, stubs_end, m, base);
    pthread_mutex_unlock(&code_lock);
    return 0;
}
// It was replaced after all, which only macOS allows.
static void code_forget(const struct np_mod *m, uint64_t base) {
    pthread_mutex_lock(&code_lock);
    for (size_t i = 0; i < ncodes; ) {
        if (codes[i].mod != m || codes[i].base != base) { i++; continue; }
        memset(code_map + codes[i].start / HOST_PAGES, 0, (codes[i].end - codes[i].start) / HOST_PAGES);
        memmove(codes + i, codes + i + 1, (--ncodes - i) * sizeof *codes);
    }
    for (size_t i = FIRST_AFTER(images, nimages, PAGE(base)); i < nimages && images[i].start <= PAGE(base); i++) images[i].mod = NULL;
    pthread_mutex_unlock(&code_lock);
}

// ---- room for data -------------------------------------------------------------
//
// iOS keeps 0x180000000 to 0xfc0000000 for the libraries all apps share, which take 7 GB
// of it. The rest is empty, and a process may replace it in its own address space: 50 GB,
// next to the 64 GB there are above the GPU's range. But iOS runs no code there. So it is
// reserved as a whole, for nothing to get there by itself, and handed out from here for
// what never is code: stacks, native heaps, files that are read.
static struct free_room { page_t start, end; } *rooms;            // by address, never next to each other
static size_t nrooms, rooms_cap;
static page_t room_start, room_end;
static pthread_mutex_t room_lock = PTHREAD_MUTEX_INITIALIZER;

static void room_find(void) {
    vm_address_t end = 0;
#if TARGET_OS_IPHONE
    const vm_address_t limit = 0xfc0000000;
    vm_address_t region = 0x180000000;
    vm_size_t len = 0;
    for (;; region += len) {               // the one that goes on up to the limit
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        if (vm_region_64(mach_task_self(), &region, &len, VM_REGION_BASIC_INFO_64, (vm_region_info_t) &info, &count, &object) != KERN_SUCCESS || region >= limit) { len = 0; break; }
        if (region + len == limit) break;
    }
    for (vm_address_t at = region; len && at < limit;) {
        vm_size_t piece = 0;
        natural_t depth = 8;
        vm_region_submap_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (vm_region_recurse_64(mach_task_self(), &at, &piece, &depth, (vm_region_info_t) &info, &count) != KERN_SUCCESS || at >= limit || !depth) break;
        if (at + piece >= limit) {         // the last entry stands for what is empty
            if (!info.protection && !info.max_protection && !info.pages_resident) end = at;
            break;
        }
        at += piece;
    }
    end = (end + (256ull << 20) - 1) & ~((256ull << 20) - 1);
    if (!end || end >= limit) { printk("SPACE: no room behind the shared libraries (%#llx+%#llx)\n", (unsigned long long) region, (unsigned long long) len); return; }
    if (mmap((void *) end, limit - end, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED) {
        printk("SPACE: iOS keeps the room behind the shared libraries: %s\n", strerror(errno));
        return;
    }
#else
    const char *gb = getenv("LX_ROOM");    // to test it
    if (!gb) return;
    void *p = mmap(NULL, strtoull(gb, NULL, 0) << 30, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return;
    end = (vm_address_t) p;
    const vm_address_t limit = end + (strtoull(gb, NULL, 0) << 30);
#endif
    rooms_cap = 256;
    if (!(rooms = malloc(rooms_cap * sizeof *rooms))) die("no memory for the list of rooms");
    rooms[nrooms++] = (struct free_room) {PAGE(end), PAGE(limit)};
    room_end = PAGE(limit);
    __atomic_store_n(&room_start, PAGE(end), __ATOMIC_RELEASE);
    printk("SPACE: %llu MB for data at %#llx\n", (unsigned long long) (limit - end) >> 20, (unsigned long long) end);
}
static void room_init(void) { static pthread_once_t once = PTHREAD_ONCE_INIT; pthread_once(&once, room_find); }
static bool in_room(page_t page) { const page_t first = __atomic_load_n(&room_start, __ATOMIC_ACQUIRE); return first && page >= first && page < room_end; }

// The free one at i without [start, end).
static void room_cut(size_t i, page_t start, page_t end) {
    const struct free_room r = rooms[i];
    if (r.start < start && end < r.end) {
        if (nrooms == rooms_cap) { rooms = realloc(rooms, (rooms_cap *= 2) * sizeof *rooms); if (!rooms) die("no memory for the list of rooms"); }
        memmove(rooms + i + 1, rooms + i, (nrooms++ - i) * sizeof *rooms);
        rooms[i].end = start; rooms[i + 1].start = end;
    } else if (r.start < start) rooms[i].end = start;
    else if (end < r.end) rooms[i].start = end;
    else memmove(rooms + i, rooms + i + 1, (--nrooms - i) * sizeof *rooms);
}
static page_t room_take(pages_t pages) {
    room_init();
    if (!room_start) return BAD_PAGE;
    page_t at = BAD_PAGE;
    pthread_mutex_lock(&room_lock);
    for (size_t i = 0; i < nrooms && at == BAD_PAGE; i++)
        if (rooms[i].end - rooms[i].start >= pages) { at = rooms[i].start; room_cut(i, at, at + pages); }
    pthread_mutex_unlock(&room_lock);
    return at;
}
static bool room_claim(page_t start, page_t end) {
    pthread_mutex_lock(&room_lock);
    const size_t i = FIRST_AFTER(rooms, nrooms, start);
    const bool free = i < nrooms && rooms[i].start <= start && rooms[i].end >= end;
    if (free) room_cut(i, start, end);
    pthread_mutex_unlock(&room_lock);
    return free;
}
static void room_give(page_t start, page_t end, int line) {
    remember((void *) ADDR(start), ADDR(end - start), line);
    // Empty before another can get it.
    if (mmap((void *) ADDR(start), ADDR(end - start), PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED) {
        printk("SPACE: cannot empty %#llx: %s\n", (unsigned long long) ADDR(start), strerror(errno));
        return;
    }
    pthread_mutex_lock(&room_lock);
    const size_t i = FIRST_AFTER(rooms, nrooms, start);
    const bool before = i && rooms[i - 1].end == start, after = i < nrooms && rooms[i].start == end;
    if (i < nrooms && rooms[i].start < end) die("room given back twice");
    if (before && after) { rooms[i - 1].end = rooms[i].end; memmove(rooms + i, rooms + i + 1, (--nrooms - i) * sizeof *rooms); }
    else if (before) rooms[i - 1].end = end;
    else if (after) rooms[i].start = start;
    else INSERT(rooms, nrooms, rooms_cap, (struct free_room) {start, end});
    pthread_mutex_unlock(&room_lock);
}

// mmap with MAP_FIXED of everything in the range except code.
static bool host_put(page_t start, page_t end, int prot, int flags, int fd, off_t offset, int line) {
    bool code;
    for (page_t p = start, next; p < end; p = next) {
        next = code_piece(p, end, &code);
        if (code) continue;
        remember((void *) ADDR(p), ADDR(next - p), line);
        if (mmap((void *) ADDR(p), ADDR(next - p), prot, flags | MAP_FIXED, fd, fd < 0 ? 0 : offset + ADDR(p - start)) == MAP_FAILED) return false;
    }
    return true;
}
#define NOTHING MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0, __LINE__

// Is the range part of the image of a library that this guest has?
static bool in_image(struct nmem *nm, page_t start, page_t end) {
    if (!nimages) return false;
    pthread_mutex_lock(&code_lock);
    const size_t i = FIRST_AFTER(images, nimages, start);
    const bool in = i < nimages && images[i].start <= start && images[i].end >= end && images[i].owner == nm;
    pthread_mutex_unlock(&code_lock);
    return in;
}
// Memory that is to be free again, except code and what keeps its place.
static void host_free(page_t start, page_t end, int line) {
    if (in_room(start)) { room_give(start, end, line); return; }
    bool code;
    for (page_t p = start, next; p < end; p = next) {
        next = code_piece(p, end, &code);
        if (code) continue;
        page_t kept = next, kept_end = next;
        if (nimages) {
            pthread_mutex_lock(&code_lock);
            const size_t i = FIRST_AFTER(images, nimages, p);
            if (i < nimages && images[i].start < next) { kept = images[i].start > p ? images[i].start : p; kept_end = images[i].end < next ? images[i].end : next; }
            pthread_mutex_unlock(&code_lock);
        }
        if (p < kept) { remember((void *) ADDR(p), ADDR(kept - p), line); (munmap)((void *) ADDR(p), ADDR(kept - p)); }
        if (kept < kept_end) host_put(kept, kept_end, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0, line);
        next = kept < kept_end ? kept_end : next;
    }
}
// The images in the range that this guest does not use any more are for others.
static void images_check(struct nmem *nm, page_t start, page_t end) {
    if (!nimages) return;
    pthread_mutex_lock(&code_lock);
    for (size_t i = FIRST_AFTER(images, nimages, start); i < nimages && images[i].start < end; i++) {
        if (images[i].owner != nm || (nm->pend < images[i].end && nm->pend_end > images[i].start)) continue;
        const size_t v = vfind(nm, images[i].start);
        if (v == nm->n || nm->v[v].start >= images[i].end) images[i].owner = NULL;
    }
    pthread_mutex_unlock(&code_lock);
}
static page_t image_take(struct nmem *nm, const struct np_mod *mod, pages_t pages) {
    page_t start = BAD_PAGE;
    if (!mod || !steady) return start;
    pthread_mutex_lock(&code_lock);
    for (size_t i = 0; i < nimages && start == BAD_PAGE; i++)
        if (images[i].mod == mod && !images[i].owner && images[i].end - images[i].start == pages) { images[i].owner = nm; start = images[i].start; }
    pthread_mutex_unlock(&code_lock);
    return start;
}
void nmem_code_counts(unsigned *all, unsigned *unused, uint64_t *bytes) {
    *all = *unused = 0; *bytes = 0;
    pthread_mutex_lock(&code_lock);
    for (size_t i = 0; i < nimages; i++) { (*all)++; if (!images[i].owner) { (*unused)++; *bytes += ADDR(images[i].end - images[i].start); } }
    pthread_mutex_unlock(&code_lock);
}

// Only a guest whose two bionic allocators have a 40-bit Scudo region
// table may use addresses above 512 GB for arbitrary native allocations.
static unsigned allocator_bits = ANDROID_VA_BITS;
void native_use_wide_allocator(void) { allocator_bits = NATIVE_VA_BITS; }

// ---- ranges for Java heaps -----------------------------------------------------

// Each process with Java needs 912 MB in one piece (image/art). Whatever is mapped
// goes to the first place that is free, so after a while the 64 GB of an iOS app
// have no such piece left, although half of them are free. These ranges are taken
// at the start and only ever used for this.
#define SLOT PAGE(912ull << 20)
// macOS can reserve these above the Android allocator's address range.
// One UI alone starts more than 40 Java processes during provisioning.
#if NATIVE_VA_BITS > ANDROID_VA_BITS
#define SLOTS 128
#else
#define SLOTS 64
#endif
#define LARGE_SLOT PAGE(1168ull << 20)
#define LARGEST_SLOT PAGE(1552ull << 20)
static struct { page_t start; pages_t pages; struct nmem *owner; } slots[SLOTS + 24];    // the last ones for compilers, which take more
static unsigned nslots;
static uint64_t space_total;               // what is free plus what is in use, at the start
static pthread_mutex_t slots_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t space_used(void) {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, (task_info_t) &info, &count) == KERN_SUCCESS ? info.virtual_size : 0;
}
static void slots_init(void) {
    uint64_t left, largest;
    room_init();
    nmem_space(&left, &largest);
    space_total = left + space_used();
    // The rest is for libraries, stacks, native heaps and graphics, up to 400 MB for
    // each process with a range, and for the app itself and games. With the room for data
    // it is less: One UI's have 230 libraries of 1 MB each.
    const uint64_t each = ADDR(SLOT) + ((room_start ? 250ull : 400ull) << 20), rest = 6ull << 30;
    const unsigned want = left > rest ? (left - rest) / each : 0;
    while (nslots < SLOTS && nslots < want) {
        void *p = MAP_FAILED;
        for (int above = NATIVE_VA_BITS > ANDROID_VA_BITS; above >= 0; above--) {
            p = mmap(above ? (void *) (1ull << ANDROID_VA_BITS) : NULL, ADDR(SLOT), PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
            if (p == MAP_FAILED || !(((uint64_t) p + ADDR(SLOT)) >> NATIVE_VA_BITS)) break;
            munmap(p, ADDR(SLOT)); p = MAP_FAILED;
        }
        if (p == MAP_FAILED) break;
        slots[nslots].start = PAGE((uint64_t) p); slots[nslots++].pages = SLOT;
    }
    printk("SPACE: %llu MB, %u ranges for Java heaps\n", (unsigned long long) space_total >> 20, nslots);
}
static bool slot_take(struct nmem *nm, pages_t pages) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, slots_init);
    if (nm->slot_end) return false;
    pthread_mutex_lock(&slots_lock);
    unsigned i = 0;
    while (i < nslots && (slots[i].owner || slots[i].pages != pages)) i++;
    if (i < nslots) { slots[i].owner = nm; nm->slot = slots[i].start; nm->slot_end = nm->slot + pages; }
    pthread_mutex_unlock(&slots_lock);
    return nm->slot_end != 0;
}
// A larger one, just mapped, becomes one of them.
static void slot_adopt(struct nmem *nm, page_t start, pages_t pages) {
    pthread_mutex_lock(&slots_lock);
    if (!nm->slot_end && nslots < sizeof slots / sizeof *slots) {
        slots[nslots].start = start; slots[nslots].pages = pages; slots[nslots++].owner = nm;
        nm->slot = start; nm->slot_end = start + pages;
    }
    pthread_mutex_unlock(&slots_lock);
}
static void slot_drop(struct nmem *nm) {
    if (!nm->slot_end) return;
    const page_t start = nm->slot, end = nm->slot_end;
    const bool keep = end - start == SLOT || any_code(start, end);
    // Empty for the next one, except for the code.
    if (keep && !host_put(start, end, PROT_NONE, NOTHING)) printk("SPACE: cannot empty the range at %#llx: %s\n", (unsigned long long) ADDR(start), strerror(errno));
    pthread_mutex_lock(&slots_lock);
    for (unsigned i = 0; i < nslots; i++) if (slots[i].owner == nm) {
        slots[i].owner = NULL;
        if (!keep) slots[i] = slots[--nslots];
        break;
    }
    pthread_mutex_unlock(&slots_lock);
    if (!keep) host_free(start, end, __LINE__);
    nm->slot = nm->slot_end = 0;
}
// The rest got too small: one range less.
static bool slot_give_up(bool low_only, uint64_t wanted) {
    pthread_mutex_lock(&slots_lock);
    unsigned i = nslots;
    // A native allocation below 512 GB cannot reuse an upper Java range.
    // Releasing those on a failed allocation would exhaust the whole pool.
    while (i && (slots[i - 1].owner || (low_only && (ADDR(slots[i - 1].start) >> allocator_bits)))) i--;
    const bool found = i--;
    if (found) {
        host_free(slots[i].start, slots[i].start + slots[i].pages, __LINE__);
        slots[i] = slots[--nslots];
        printk("SPACE: %u ranges for Java heaps left, for %llu KB of %s\n", nslots, (unsigned long long) wanted >> 10, current ? current->comm : "-");
    }
    pthread_mutex_unlock(&slots_lock);
    return found;
}
// The app and iOS's frameworks also need some, and cannot ask.
static void keep_some_space(void) {
    static _Atomic unsigned calls;
    if (calls++ % 64 || !space_total) return;
    const uint64_t used = space_used();
    if (used && used + (3ull << 29) > space_total) slot_give_up(false, 0);
}

bool nmem_has_java(struct mem *mem) { return mem->nm && mem->nm->slot_end; }

// Whether something should end before a process with Java starts, as the rest is
// nearly full. Giving up a range instead would leave too few of them for good.
bool nmem_tight(uint64_t len) {
    if (PAGE(len) != SLOT || !space_total) return false;
    const uint64_t used = space_used();
    return used && used + (4ull << 30) > space_total;
}

// ---- lookup ----------------------------------------------------------------

// First VMA that ends after page.
static size_t vfind(struct nmem *nm, page_t page) {
    size_t h = nm->last;
    if (h < nm->n && nm->v[h].start <= page && page < nm->v[h].end) return h;
    size_t lo = 0, hi = nm->n;
    while (lo < hi) { size_t mid = (lo + hi) / 2; if (nm->v[mid].end <= page) lo = mid + 1; else hi = mid; }
    nm->last = lo;
    return lo;
}
static struct vma *vat(struct nmem *nm, page_t page) {
    size_t i = vfind(nm, page);
    return i < nm->n && nm->v[i].start <= page ? &nm->v[i] : NULL;
}

// Callers of mem_pt only read the entry (or write through entry->data), and
// hold at most a few at a time.
struct pt_entry *nmem_pt(struct mem *mem, page_t page) {
    static __thread struct pt_entry ring[8];
    static __thread unsigned next;
    struct vma *v = vat(mem->nm, page);
    if (!v) return NULL;
    struct pt_entry *e = &ring[next++ % 8];
    e->data = v->data;
    e->offset = v->offset + ((page - v->start) << PAGE_BITS);
    e->flags = v->flags;
    return e;
}

void nmem_next_page(struct mem *mem, page_t *page) {
    page_t p = *page + 1;
    size_t i = vfind(mem->nm, p);
    if (i == mem->nm->n) *page = MEM_PAGES;
    else *page = p < mem->nm->v[i].start ? mem->nm->v[i].start : p;
}

void nmem_page_counts(struct mem *mem, unsigned long *mapped, unsigned long *shared, unsigned long *anonymous) {
    for (size_t i = 0; i < mem->nm->n; i++) {
        struct vma *v = &mem->nm->v[i];
        if (!(v->flags & P_RWX)) continue;
        *mapped += v->end - v->start;
        if (v->flags & P_SHARED) *shared += v->end - v->start;
        else if (v->flags & P_ANONYMOUS) *anonymous += v->end - v->start;
    }
}

// ---- bookkeeping -----------------------------------------------------------

static bool vinsert(struct nmem *nm, size_t at, struct vma v) {
    if (nm->n == nm->cap) {
        size_t cap = nm->cap ? nm->cap * 2 : 64;
        struct vma *n = realloc(nm->v, cap * sizeof *n);
        if (!n) return false;
        nm->v = n; nm->cap = cap;
    }
    memmove(nm->v + at + 1, nm->v + at, (nm->n - at) * sizeof *nm->v);
    nm->v[at] = v;
    nm->n++;
    return true;
}
// Make page a VMA boundary.
static bool vsplit(struct nmem *nm, page_t page) {
    struct vma *v = vat(nm, page);
    if (!v || v->start == page) return true;
    size_t i = v - nm->v;
    struct vma tail = *v;
    tail.offset += (page - v->start) << PAGE_BITS;
    tail.start = page;
    if (!vinsert(nm, i + 1, tail)) return false;
    nm->v[i].end = page;
    tail.data->refcount++;
    return true;
}
// Memory of this guest that is to be free again.
static void give_back(struct nmem *nm, page_t start, page_t end) {
    if (start < nm->slot_end && end > nm->slot) {
        const page_t a = start > nm->slot ? start : nm->slot, b = end < nm->slot_end ? end : nm->slot_end;
        host_put(a, b, PROT_NONE, NOTHING);
        if (start < a) host_free(start, a, __LINE__);
        start = b;
    }
    if (start < end) host_free(start, end, __LINE__);
}
// Its range is free for others when nothing is mapped there.
static void slot_check(struct nmem *nm) {
    if (!nm->slot_end || (nm->pend < nm->slot_end && nm->pend_end > nm->slot)) return;
    const size_t i = vfind(nm, nm->slot);
    if (i == nm->n || nm->v[i].start >= nm->slot_end) slot_drop(nm);
}

static void changed(struct mem *mem) { __atomic_add_fetch(&mem->mmu.changes, 1, __ATOMIC_RELEASE); }

static void drop_modules(struct mem *mem, uint64_t start, uint64_t end);

// Forget VMAs in a range without touching the host mapping.
static bool vdrop(struct mem *mem, page_t start, page_t end) {
    struct nmem *nm = mem->nm;
    if (!vsplit(nm, start) || !vsplit(nm, end)) return false;
    size_t a = vfind(nm, start), b = a;
    while (b < nm->n && nm->v[b].start < end) {
        if (nm->v[b].flags & P_EXEC) asbestos_invalidate_range(mem->mmu.asbestos, nm->v[b].start, nm->v[b].end);
        data_release(nm->v[b].data);
        b++;
    }
    if (a != b) {
        memmove(nm->v + a, nm->v + b, (nm->n - b) * sizeof *nm->v);
        nm->n -= b - a;
        changed(mem);
    }
    nm->last = 0;
    return true;
}

static bool within(page_t start, page_t end, page_t a, page_t b) { return start >= a && end <= b; }

// Give back the parts of the pending hole that nobody mapped.
static void release_pending(struct nmem *nm) {
    const page_t from = nm->pend, to = nm->pend_end;
    page_t p = nm->pend;
    while (p < nm->pend_end) {
        size_t i = vfind(nm, p);
        page_t next = i < nm->n ? nm->v[i].start : nm->pend_end;
        if (next > nm->pend_end) next = nm->pend_end;
        if (next > p) give_back(nm, p, next);
        if (i >= nm->n || nm->v[i].start >= nm->pend_end) break;
        p = nm->v[i].end;
    }
    nm->pend = nm->pend_end = 0;
    slot_check(nm);
    images_check(nm, from, to);
}

static bool host_reserve(page_t start, pages_t pages) {
    if (in_room(start)) return room_claim(start, start + pages);
    vm_address_t a = ADDR(start);
    if (vm_map(mach_task_self(), &a, ADDR(pages), 0, VM_FLAGS_FIXED, MACH_PORT_NULL, 0, FALSE,
            VM_PROT_NONE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE) != KERN_SUCCESS) return false;
    return true;
}

// Unmap host memory whose VMAs are gone or about to go. A range must be given
// back exactly once: another process may be handed it right after. So the
// pending hole is settled first, while the VMAs still tell the two apart.
static void settle_pending(struct nmem *nm, page_t a, page_t b) {
    if (nm->pend_end > a && nm->pend < b) release_pending(nm);
}

// Every page of the range must belong to this guest before it is replaced:
// it is mapped, reserved, or free in the host and claimed now.
static bool own(struct nmem *nm, page_t start, page_t end) {
    page_t p = start;
    while (p < end) {
        size_t i = vfind(nm, p);
        if (i < nm->n && nm->v[i].start <= p) { p = nm->v[i].end; continue; }
        page_t next = i < nm->n && nm->v[i].start < end ? nm->v[i].start : end;
        if (!within(p, next, nm->pend, nm->pend_end) && !within(p, next, nm->brk, nm->brk_end) && !within(p, next, nm->slot, nm->slot_end) && !in_image(nm, p, next) && !host_reserve(p, next - p)) {
            // Partly reserved is still fine if the rest can be claimed.
            bool ok = true;
            for (page_t q = p; q < next; q += HOST_PAGES)
                if (!within(q, q + HOST_PAGES, nm->pend, nm->pend_end) && !within(q, q + HOST_PAGES, nm->brk, nm->brk_end) && !within(q, q + HOST_PAGES, nm->slot, nm->slot_end) && !in_image(nm, q, q + HOST_PAGES) &&
                        !host_reserve(q, HOST_PAGES)) { ok = false; break; }
            if (!ok) return false;
        }
        p = next;
    }
    return true;
}

bool nmem_is_hole(struct mem *mem, page_t start, pages_t pages) {
    struct nmem *nm = mem->nm;
    pages = HOST_ROUND(pages);
    if (!pages) return true;
    if (start % HOST_PAGES) return false;
    size_t i = vfind(nm, start);
    if (i < nm->n && nm->v[i].start < start + pages) return false;
    if (within(start, start + pages, nm->brk, nm->brk_end) || within(start, start + pages, nm->pend, nm->pend_end) ||
        within(start, start + pages, nm->slot, nm->slot_end) || in_image(nm, start, start + pages)) return true;
    if (ADDR(start + pages) >> NATIVE_VA_BITS || !host_reserve(start, pages)) return false;
    release_pending(nm);
    nm->pend = start; nm->pend_end = start + pages;
    return true;
}

// The kernel looks for room in a range of its own choice, which can be full or
// lie above that of native_map while there is room elsewhere. Search all of it,
// from where the last search ended.
static void *low_hole(uint64_t size) {
    static _Atomic vm_address_t hint = 1ull << 32;
    const vm_address_t end = 1ull << allocator_bits, first = hint;
    vm_address_t at = first, limit = end;
    for (;;) {
        vm_address_t next = at;
        vm_size_t len = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        if (at < limit && vm_region_64(mach_task_self(), &next, &len, VM_REGION_BASIC_INFO_64, (vm_region_info_t) &info, &count, &object) != KERN_SUCCESS)
            next = end;
        if (at + size <= end && next >= at + size && host_reserve(PAGE(at), PAGE(size))) {
            hint = at + size;
            return (void *) at;
        }
        at = (next + len + NP_PAGE - 1) & ~(uint64_t) (NP_PAGE - 1);
        if (at >= limit || !len) {
            if (limit != end || first == 1ull << 32) return MAP_FAILED;
            limit = first;                 // second round, up to where the first began
            at = 1ull << 32;
        }
    }
}

// What is left of the address space, which all processes share, in bytes.
void nmem_space(uint64_t *left, uint64_t *largest) {
    const uint64_t limit = 1ull << NATIVE_VA_BITS;
    *left = *largest = 0;
    for (vm_address_t at = 1ull << 32; at < limit;) {
        vm_address_t next = at;
        vm_size_t len = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        const bool last = vm_region_64(mach_task_self(), &next, &len, VM_REGION_BASIC_INFO_64, (vm_region_info_t) &info, &count, &object) != KERN_SUCCESS;
        if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
        if (last || next > limit) next = limit;
        if (next > at) {
            *left += next - at;
            if (next - at > *largest) *largest = next - at;
        }
        if (next == limit) break;
        at = next + len;
    }
    pthread_mutex_lock(&slots_lock);
    for (unsigned i = 0; i < nslots; i++) if (!slots[i].owner) {
        *left += ADDR(slots[i].pages);
        if (*largest < ADDR(slots[i].pages)) *largest = ADDR(slots[i].pages);
    }
    pthread_mutex_unlock(&slots_lock);
}

// ART returns what its heap will not use of its range (MemMap::TrimWindow), which stays
// reserved for the next process. Until then it is good for all else of this one. From
// the end down. Only for memory that is written: signed code would stay in the range.
static page_t hole_in_slot(struct nmem *nm, pages_t pages) {
    page_t end = nm->slot_end;
    size_t i = vfind(nm, nm->slot_end);
    // The last one can go on behind the range: anonymous neighbours are one vma.
    if (i < nm->n && nm->v[i].start < end) end = nm->v[i].start;
    for (; ; i--) {                        // vmas from the last one down
        const struct vma *v = i ? &nm->v[i - 1] : NULL;
        const page_t from = v && v->end > nm->slot ? v->end : nm->slot;
        if (from < end) {
            page_t at = (end - pages) & ~(page_t) (HOST_PAGES - 1);
            while (end >= from + pages && at >= from && (any_code(at, at + pages) || in_image(nm, at, at + pages) || (at < nm->pend_end && at + pages > nm->pend))) {
                if (at < from + pages) { at = 0; break; }
                at -= pages;
            }
            if (end >= from + pages && at >= from && at) return at;
        }
        if (!v || v->start <= nm->slot) return BAD_PAGE;
        if (v->start < end) end = v->start;
    }
}

// For what never is code. What is written right away can also go to the process's own range.
page_t nmem_find_hole_for_data(struct mem *mem, pages_t pages, bool written) {
    struct nmem *nm = mem->nm;
    const pages_t host = HOST_ROUND(pages ? pages : 1);
    page_t at = written && nm->slot_end && ADDR(nm->slot_end) >> allocator_bits == 0 && host <= PAGE(16 << 20) ? hole_in_slot(nm, host) : BAD_PAGE;
    if (at == BAD_PAGE && host <= PAGE(1ull << 30) && !(written && nm->makes_code)) at = room_take(host);
    if (at == BAD_PAGE) return nmem_find_hole(mem, pages);
    release_pending(nm);
    nm->pend = at; nm->pend_end = at + host;
    return at;
}

page_t nmem_find_hole(struct mem *mem, pages_t pages) {
    struct nmem *nm = mem->nm;
    pages = HOST_ROUND(pages ? pages : 1);
    const bool window = pages == SLOT || pages == LARGE_SLOT || pages == LARGEST_SLOT;
    if (window) {
        release_pending(nm);
        if (slot_take(nm, pages)) { nm->pend = nm->slot; nm->pend_end = nm->slot_end; return nm->pend; }
    }
    keep_some_space();
    void *p;
    do {
        p = mmap(NULL, ADDR(pages), PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED || ((uint64_t) p + ADDR(pages)) >> allocator_bits) {
            if (p != MAP_FAILED) munmap(p, ADDR(pages));
            p = low_hole(ADDR(pages));
        }
    } while (p == MAP_FAILED && pages < SLOT && slot_give_up(true, ADDR(pages)));
    if (p == MAP_FAILED) return BAD_PAGE;
    release_pending(nm);
    nm->pend = PAGE((uint64_t) p); nm->pend_end = nm->pend + pages;
    if (window && pages != SLOT) slot_adopt(nm, nm->pend, pages);
    return nm->pend;
}

// Bionic's linker is about to load a library: it reserves memory for it. ElfReader::Load
// has its object in a register that calls preserve, with the file and what of its header it read. The image of an
// earlier process with the same library is taken again then. *given is smaller than what was
// asked for, which is up to 512 KB more for the alignment; the linker unmaps that part next.
#define LINKER_ALIGN PAGE(256ull << 10)
page_t nmem_find_library(struct mem *mem, uint64_t object, pages_t pages, pages_t *given) {
    struct nmem *nm = mem->nm;
    struct vma *v = object % 8 ? NULL : vat(nm, PAGE(object));
    if (!v || !(v->flags & P_READ) || ADDR(v->end) < object + 0x140) return BAD_PAGE;
    const uint8_t *o = (const uint8_t *) object;
    if (memcmp(o + 0x38, "\177ELF\2", 5) || *(const uint64_t *) (o + 0x28) % NP_PAGE) return BAD_PAGE;
    const uint64_t size = *(const uint64_t *) (o + 0x138);
    if (!size || size % NP_PAGE || ADDR(pages) < size || ADDR(pages) > size + ADDR(2 * LINKER_ALIGN)) return BAD_PAGE;
    struct fd *fd = f_get_retain(*(const int *) (o + 0x20));
    if (!fd) return BAD_PAGE;
    off_t at;
    const struct np_mod *m = native_find_at(fd, *(const off_t *) (o + 0x28), &at);
    if (at != *(const off_t *) (o + 0x28)) m = NULL;
    fd_close(fd);
    if (!m || m->stub_end > size) return BAD_PAGE;
    page_t start = image_take(nm, m, PAGE(size));
    if (start != BAD_PAGE) {
        release_pending(nm);
        nm->pend = start; nm->pend_end = start + PAGE(size);
        if (pages > PAGE(size)) { nm->tail = nm->pend_end; nm->tail_end = start + pages; }
        nm->expect.mod = NULL;
        *given = PAGE(size);
        return start;
    }
    if ((start = nmem_find_hole(mem, pages)) == BAD_PAGE) return BAD_PAGE;
    nm->expect.mod = m; nm->expect.start = pages == PAGE(size) ? start : (start + LINKER_ALIGN - 1) & ~(LINKER_ALIGN - 1); nm->expect.pages = PAGE(size);
    *given = pages;
    return start;
}

// One UI 9's linker aligns a library to 256 KB, and then moves it by a random number
// of pages within what that leaves. iOS never lets go of code, so each of up to 16
// places would be taken for good, in every process. ReserveWithAlignmentPadding has
// that step, a page, in x27, next to the alignment (x23), its mask (x28), the size
// (x20) and what it asks for (x21). With steps of the alignment there is one place.
void nmem_steady_linker(struct cpu_state *cpu) {
    const uint64_t align = ADDR(LINKER_ALIGN), *x = cpu->regs;
    if (x[27] == NP_PAGE && x[23] == align && x[28] == -align && x[1] == x[21] &&
            x[21] == ((x[20] + align - 1) & -align) + align - NP_PAGE) cpu->regs[27] = align;
}

page_t nmem_find_hole_for_file(struct mem *mem, struct fd *fd, pages_t pages, bool run) {
    const struct np_mod *m = native_find(fd);
    if (m && ADDR(HOST_ROUND(pages)) < m->text_end) m = NULL;    // reads the headers, say
    if (m && PAGE(m->stub_end) > pages) pages = PAGE(m->stub_end);
    pages = HOST_ROUND(pages);
    if (!run) return m ? nmem_find_hole(mem, pages) : nmem_find_hole_for_data(mem, pages, false);   // by a linker that is not bionic's, or to read it
    page_t start = image_take(mem->nm, m, pages);
    if (start != BAD_PAGE) {
        release_pending(mem->nm);
        mem->nm->pend = start; mem->nm->pend_end = start + pages;
        return start;
    }
    start = nmem_find_hole(mem, pages);
    if (m && start != BAD_PAGE) { mem->nm->expect.mod = m; mem->nm->expect.start = start; mem->nm->expect.pages = pages; }
    return start;
}

// Whether a loader would reserve this much for the file, of which only the headers are read.
static bool spans(struct fd *fd, uint64_t size) {
    struct stat st;
    struct elf_header64 eh;
    struct prg_header64 ph[32];
    if (fd->real_fd < 0 || !fd->ops->pread || fstat(fd->real_fd, &st) || !S_ISREG(st.st_mode) || (uint64_t) st.st_size < size / 2) return false;
    if (fd->ops->pread(fd, &eh, sizeof eh, 0) != sizeof eh || memcmp(&eh.magic, ELF_MAGIC, 4) || eh.bitness != ELF_64BIT || eh.type != ELF_DYNAMIC) return false;
    if (eh.phent_size != sizeof *ph || !eh.phent_count || eh.phent_count > sizeof ph / sizeof *ph) return false;
    if (fd->ops->pread(fd, ph, eh.phent_count * sizeof *ph, eh.prghead_off) != (ssize_t) (eh.phent_count * sizeof *ph)) return false;
    uint64_t first = UINT64_MAX, last = 0;
    for (int i = 0; i < eh.phent_count; i++) {
        if (ph[i].type != PT_LOAD) continue;
        if (ph[i].vaddr < first) first = ph[i].vaddr;
        if (ph[i].vaddr + ph[i].memsize > last) last = ph[i].vaddr + ph[i].memsize;
    }
    return first < NP_PAGE && HOST_ROUND(PAGE(last + PAGE_SIZE - 1)) == HOST_ROUND(PAGE(size));
}
// ART loads a compiled file itself if the linker may not, as for the apps in an APEX: Google
// Play services has 500 MB there. It has the file open when it reserves the memory for it.
page_t nmem_find_open_file(struct mem *mem, pages_t pages) {
    if (ADDR(pages) < 4ull << 20) return BAD_PAGE;           // a small one can stay behind
    for (fd_t f = 0; ; f++) {
        lock(&current->files->lock);
        const bool over = (unsigned) f >= current->files->size;
        unlock(&current->files->lock);
        if (over) return BAD_PAGE;
        struct fd *fd = f_get_retain(f);
        if (!fd) continue;
        page_t page = BAD_PAGE;
        if (spans(fd, ADDR(pages))) {
            const struct np_mod *m = native_find(fd);
            if (m && PAGE(m->stub_end) <= pages) page = nmem_find_hole_for_file(mem, fd, pages, true);
        }
        fd_close(fd);
        if (page != BAD_PAGE) return page;
    }
}

void nmem_reserve_brk(struct mem *mem, page_t start, pages_t pages) {
    if (!within(start, start + pages, mem->nm->pend, mem->nm->pend_end)) return;
    mem->nm->brk = start; mem->nm->brk_end = start + pages;
    mem->nm->pend = mem->nm->pend_end = 0;
}

// ---- mapping ---------------------------------------------------------------

static int host_prot(unsigned flags) {
    int prot = PROT_NONE;
    if (flags & P_RWX) prot |= PROT_READ;
    if ((flags & P_WRITE) && !(flags & P_NO_SHARED_WRITE)) prot |= PROT_WRITE;
    return prot;
}

static struct data *new_data(page_t start, pages_t pages, size_t offset) {
    struct data *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->identity = true;
    d->data = (void *) (ADDR(start) - offset);
    d->size = ADDR(pages) + offset;
    d->mapping_offset = offset;
    d->host_fd = -1;
    d->refcount = 1;
    return d;
}

static int add(struct mem *mem, page_t start, pages_t pages, size_t offset, unsigned flags) {
    struct nmem *nm = mem->nm;
    struct data *d = new_data(start, pages, offset);
    if (!d) return _ENOMEM;
    struct vma v = {start, start + pages, d, offset, flags};
    if (!vinsert(nm, vfind(nm, start), v)) { free(d); return _ENOMEM; }
    nm->last = 0;
    changed(mem);
    return 0;
}

// ---- files that all read ---------------------------------------------------------

// What is only read can have the same address in all processes, so one host mapping
// serves them all: framework.jar, the ICU data, the resources of apps. That was half
// of the addresses of a process outside its Java heap.
struct common {
    struct common *next;
    dev_t dev; ino_t ino; struct timespec changed;
    off_t offset;
    page_t start; pages_t pages;
    unsigned refs;
};
static struct common *commons;
static pthread_mutex_t commons_lock = PTHREAD_MUTEX_INITIALIZER;

void nmem_common_put(struct common *c) {
    pthread_mutex_lock(&commons_lock);
    if (--c->refs == 0) {
        struct common **p = &commons;
        while (*p != c) p = &(*p)->next;
        *p = c->next;
        host_free(c->start, c->start + c->pages, __LINE__);
        free(c);
    }
    pthread_mutex_unlock(&commons_lock);
}

static bool only_data(int fd) {
    struct { uint8_t ident[16]; uint16_t type, machine; uint32_t version; uint64_t entry, phoff, shoff;
             uint32_t flags; uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx; } eh;
    struct { uint32_t type, flags; uint64_t off, vaddr, paddr, filesz, memsz, align; } ph[16];
    if (pread(fd, &eh, sizeof eh, 0) != sizeof eh || memcmp(eh.ident, "\177ELF\2", 5) || eh.phentsize != sizeof ph[0] ||
            eh.phnum > 16 || pread(fd, ph, eh.phnum * sizeof ph[0], eh.phoff) != (ssize_t) (eh.phnum * sizeof ph[0])) return false;
    int loads = 0;
    for (int i = 0; i < eh.phnum; i++)
        if (ph[i].type == 1) { if (ph[i].flags != 4 || ph[i].off || loads++) return false; }
    return loads == 1;
}

// A process that has it cannot make it writable or map something over a part of it. So
// only what nobody does that with, and no files that change while they are mapped.
static bool only_read(struct fd *fd) {
    static const char *const places[] = {"/system/", "/apex/", "/vendor/", "/product/", "/system_ext/"};
    char name[MAX_PATH] = "";
    if (!fd->mount || generic_getpath(fd, name) < 0) return false;
    const size_t n = strlen(name);
    if (n > 4 && !strcmp(name + n - 4, ".apk")) return true;
    if (n > 3 && !strcmp(name + n - 3, ".so")) return false;
    for (size_t i = 0; i < sizeof places / sizeof *places; i++) if (!strncmp(name, places[i], strlen(places[i]))) return true;
    return false;
}

// BAD_PAGE if the file is not of this kind.
page_t nmem_map_common(struct mem *mem, struct fd *fd, pages_t pages, off_t offset, unsigned flags) {
    struct stat st;
    pages = HOST_ROUND(pages);
    if (pages < PAGE(1 << 16) || offset < 0 || offset % NP_PAGE || fstat(fd->real_fd, &st) < 0 || !S_ISREG(st.st_mode) ||
            (uint64_t) st.st_size + NP_PAGE <= offset + ADDR(pages) ||
            !(only_read(fd) || (!offset && pages >= PAGE(1 << 20) && only_data(fd->real_fd)))) return BAD_PAGE;
    pthread_mutex_lock(&commons_lock);
    struct common *c;
    for (c = commons; c; c = c->next)
        if (c->dev == st.st_dev && c->ino == st.st_ino && c->pages == pages && c->offset == offset &&
                !memcmp(&c->changed, &st.st_mtimespec, sizeof c->changed)) {
            const size_t i = vfind(mem->nm, c->start);       // who maps it twice gets another
            if (i == mem->nm->n || mem->nm->v[i].start >= c->start + pages) break;
        }
    if (!c && (c = calloc(1, sizeof *c))) {
        const page_t room = room_take(pages);
        void *p = mmap(room == BAD_PAGE ? NULL : (void *) ADDR(room), ADDR(pages), PROT_READ, MAP_PRIVATE | (room == BAD_PAGE ? 0 : MAP_FIXED), fd->real_fd, offset);
        if (room != BAD_PAGE) { if (p == MAP_FAILED) room_give(room, room + pages, __LINE__); }
        else if (p == MAP_FAILED || ((uint64_t) p + ADDR(pages)) >> allocator_bits) {
            if (p != MAP_FAILED) munmap(p, ADDR(pages));
            p = low_hole(ADDR(pages));
            if (p != MAP_FAILED && mmap(p, ADDR(pages), PROT_READ, MAP_PRIVATE | MAP_FIXED, fd->real_fd, offset) == MAP_FAILED) {
                munmap(p, ADDR(pages));
                p = MAP_FAILED;
            }
        }
        if (p == MAP_FAILED) { free(c); c = NULL; }
        else {
            *c = (struct common) {.next = commons, .dev = st.st_dev, .ino = st.st_ino, .changed = st.st_mtimespec, .offset = offset,
                .start = PAGE((uint64_t) p), .pages = pages};
            commons = c;
        }
    }
    if (c) c->refs++;
    pthread_mutex_unlock(&commons_lock);
    if (!c) return BAD_PAGE;
    if (add(mem, c->start, pages, 0, flags) < 0) {
        nmem_common_put(c);
        return BAD_PAGE;
    }
    vat(mem->nm, c->start)->data->common = c;
    return c->start;
}

// Memory that somebody else maps and unmaps.
static bool elsewhere(const struct data *d) { return d->common || d->foreign; }

// Memory of the GPU driver: only listed here.
int nmem_map_foreign(struct mem *mem, page_t start, pages_t pages) {
    if (ADDR(start + pages) >> NATIVE_VA_BITS) return _ENOMEM;
    size_t i = vfind(mem->nm, start);
    if (i < mem->nm->n && mem->nm->v[i].start < start + pages) return _EEXIST;
    int err = add(mem, start, pages, 0, P_READ | P_WRITE | P_SHARED);
    if (err < 0) return err;
    struct data *d = vat(mem->nm, start)->data;
    d->foreign = true;
    d->name = "/dev/dri/renderD128";
    return 0;
}

static int prepare(struct mem *mem, page_t start, pages_t pages) {
    for (size_t i = vfind(mem->nm, start); i < mem->nm->n && mem->nm->v[i].start < start + pages; i++)
        if (elsewhere(mem->nm->v[i].data)) return _ENOMEM;   // others use it too
    if (start % HOST_PAGES) {
        printk("NATIVE: unaligned mapping at %#llx\n", (unsigned long long) ADDR(start));
        return _EINVAL;
    }
    if (ADDR(start + pages) >> NATIVE_VA_BITS || !own(mem->nm, start, start + pages)) return _ENOMEM;
    drop_modules(mem, ADDR(start), ADDR(start + pages));
    return vdrop(mem, start, start + pages) ? 0 : _ENOMEM;
}

int nmem_map(struct mem *mem, page_t start, pages_t pages, void *memory, size_t offset, unsigned flags) {
    if (memory == MAP_FAILED) return errno_map();
    pages_t want = pages;
    pages = HOST_ROUND(pages);
    if (offset % NP_PAGE && memory != vdso_data) return _EINVAL;
    int err = prepare(mem, start, pages);
    if (err < 0) return err;
    if (any_code(start, start + pages)) { in_the_way(mem, start, start + pages, __LINE__); return _ENOMEM; }
    if (memory == vdso_data) {
        void *p = mmap(taking(start, ADDR(pages)), ADDR(pages), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        if (p == MAP_FAILED) return _ENOMEM;
        memcpy(p, memory, ADDR(want));
    } else {
        vm_address_t to = ADDR(start);
        vm_prot_t cur, max;
        kern_return_t kr = vm_remap(mach_task_self(), &to, ADDR(pages), 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
            mach_task_self(), (uintptr_t) memory + offset, FALSE, &cur, &max, VM_INHERIT_NONE);
        if (kr != KERN_SUCCESS) { printk("NATIVE: remap failed: %d\n", kr); return _ENOMEM; }
        munmap(memory, ADDR(pages) + offset);
    }
    mprotect((void *) ADDR(start), ADDR(pages), host_prot(flags));
    return add(mem, start, pages, offset, flags);
}

// The segment that keeps room for the stubs (elfpack.c) is mapped after them.
static bool is_stubs(struct nmem *nm, page_t start, pages_t pages) {
    for (size_t i = nm->nmods; i-- > 0; ) {
        const struct module *m = &nm->mods[i];
        if (m->mod->stub_start != m->mod->stub_end && ADDR(start) == m->base + m->mod->stub_start && ADDR(start + pages) >= m->base + m->mod->stub_end) return true;   // the room may be larger
    }
    return false;
}

int nmem_map_nothing(struct mem *mem, page_t start, pages_t pages, unsigned flags) {
    if (!pages) return 0;
    pages = HOST_ROUND(pages);
    if ((flags & P_RWX) == P_READ && is_stubs(mem->nm, start, pages)) return 0;
    int err = prepare(mem, start, pages);
    if (err < 0) return err;
    if ((flags & P_RWX) && any_code(start, start + pages)) { in_the_way(mem, start, start + pages, __LINE__); return _ENOMEM; }
    if (!host_put(start, start + pages, host_prot(flags), NOTHING)) return errno_map();
    // Neighbouring anonymous memory is one VMA, as on Linux; allocators that
    // grow in small steps would otherwise leave thousands of them.
    struct nmem *nm = mem->nm;
    flags |= P_ANONYMOUS;
    size_t i = vfind(nm, start);
    if (i > 0 && !(flags & (P_SHARED | P_GROWSDOWN)) && nm->v[i - 1].end == start && nm->v[i - 1].flags == flags &&
            !nm->v[i - 1].data->name && !nm->v[i - 1].data->fd) {
        nm->v[i - 1].end += pages;
        changed(mem);
        return 0;
    }
    return add(mem, start, pages, 0, flags);
}

int nmem_unmap(struct mem *mem, page_t start, pages_t pages) {
    struct nmem *nm = mem->nm;
    page_t end = pages > MEM_PAGES - start ? MEM_PAGES : start + pages;
    if (nm->tail_end && end == nm->tail_end) {                    // see nmem_find_library
        if (start >= nm->tail) { nm->tail = nm->tail_end = 0; return 0; }
        end = nm->tail; nm->tail = nm->tail_end = 0;
    }
    const page_t from = start;
    size_t i = vfind(nm, start);
    if (i == nm->n || nm->v[i].start >= end) return 0;
    if (start < nm->v[i].start) start = nm->v[i].start;
    drop_modules(mem, ADDR(start), ADDR(end));
    // Collect the mapped runs first: the bookkeeping goes before the memory,
    // or another thread's new mapping could land in a range still listed here.
    for (;;) {
        i = vfind(nm, start);
        if (i == nm->n || nm->v[i].start >= end) break;
        page_t a = nm->v[i].start > start ? nm->v[i].start : start, b = nm->v[i].end;
        if (elsewhere(nm->v[i].data)) {    // goes away with its last user
            if (b > end) b = end;
            if (!vdrop(mem, a, b)) return _ENOMEM;
            start = b;
            continue;
        }
        while (b < end && i + 1 < nm->n && nm->v[i + 1].start == b && !elsewhere(nm->v[i + 1].data)) b = nm->v[++i].end;
        if (b > end) b = end;
        // The heap's range stays reserved until nmem_destroy; never unmap it as part of a run.
        if (a < nm->brk && b > nm->brk) b = nm->brk;
        else if (a < nm->brk_end && b > nm->brk_end) b = nm->brk_end;
        settle_pending(nm, a, b);
        if (!vdrop(mem, a, b)) return _ENOMEM;
        if (a >= nm->brk && b <= nm->brk_end)
            host_put(a, b, PROT_NONE, NOTHING);
        else give_back(nm, a, b);
        start = b;
    }
    slot_check(nm);
    images_check(nm, from, end);
    return 0;
}

void nmem_destroy(struct mem *mem) {
    struct nmem *nm = mem->nm;
    release_pending(nm);
    nmem_unmap(mem, 0, MEM_PAGES);
    if (nm->brk_end) host_free(nm->brk, nm->brk_end, __LINE__);
    slot_drop(nm);
    free(nm->mods); free(nm->v); free(nm->paper); free(nm);
    mem->nm = NULL;
}

// ---- reservations larger than the address space --------------------------------

// Sandboxes (Firefox puts each library it compiled through WebAssembly in one)
// reserve many gigabytes to do without bounds checks, and use a few megabytes
// at the start. All guest processes share the address space of one app, which
// is 64 GB or less on iOS, so only the start is claimed. The rest exists on
// paper: other mappings may lie there. It is claimed, if it is free, when the
// guest makes it accessible.
#define PAPER_HEAD PAGE(256ull << 20)
static const char paper_name[] = "[reserved]";

static int paper_claim(struct mem *mem, page_t start, pages_t pages) {
    int err = prepare(mem, start, pages);
    if (err < 0) return err;
    if (!host_put(start, start + pages, PROT_NONE, NOTHING)) return errno_map();
    if ((err = add(mem, start, pages, 0, P_ANONYMOUS)) < 0) return err;
    vat(mem->nm, start)->data->name = paper_name;
    return 0;
}

page_t nmem_reserve_paper(struct mem *mem, pages_t pages) {
    struct nmem *nm = mem->nm;
    release_pending(nm);
    struct paper *list = realloc(nm->paper, (nm->npaper + 1) * sizeof *list);
    if (!list) return BAD_PAGE;
    nm->paper = list;
    // Whoever needs alignment asks for more and gives back the ends. Hand out
    // an aligned start, so that the part in use is the part claimed here.
    const page_t align = pages >= PAGE(1ull << 34) ? PAGE(1ull << 33) : pages >= PAGE(1ull << 32) ? PAGE(1ull << 32) : PAPER_HEAD;
    for (page_t at = PAGE(1ull << ANDROID_VA_BITS) - align; at; at -= align) {
        size_t i = vfind(nm, at);
        if ((i < nm->n && nm->v[i].start < at + PAPER_HEAD) || !host_reserve(at, PAPER_HEAD)) continue;
        nm->pend = at; nm->pend_end = at + PAPER_HEAD;
        if (paper_claim(mem, at, PAPER_HEAD) < 0) { release_pending(nm); return BAD_PAGE; }
        nm->pend = nm->pend_end = 0;
        nm->paper[nm->npaper++] = (struct paper) {at, at + pages};
        return at;
    }
    return BAD_PAGE;
}

// The same for one of which only the first HEAD pages can ever be used.
page_t nmem_reserve_start(struct mem *mem, pages_t pages, pages_t head) {
    struct nmem *nm = mem->nm;
    page_t at = nmem_find_hole(mem, head);
    if (at == BAD_PAGE) return BAD_PAGE;
    struct paper *list = realloc(nm->paper, (nm->npaper + 1) * sizeof *list);
    if (list) nm->paper = list;
    if (!list || paper_claim(mem, at, head) < 0) { release_pending(nm); return BAD_PAGE; }
    nm->paper[nm->npaper++] = (struct paper) {at, at + pages};
    return at;
}

// Unmap all or one end of a reservation. False if the range is not that.
bool nmem_unmap_paper(struct mem *mem, page_t start, pages_t pages) {
    struct nmem *nm = mem->nm;
    page_t end = start + pages;
    // Reservations can overlap each other. Their ends are given back right after
    // they are made, so the newest one that fits is meant.
    struct paper *p = NULL;
    for (size_t i = nm->npaper; i-- && !p; ) {
        struct paper *c = &nm->paper[i];
        if ((c->start == start && c->end >= end) || (c->start < start && c->end == end)) p = c;
    }
    if (!p) return false;
    for (size_t i = vfind(nm, start); i < nm->n && nm->v[i].start < end; ) {
        bool other = nm->v[i].data->name != paper_name;
        for (struct paper *c = nm->paper; c < nm->paper + nm->npaper && !other; c++)
            other = c != p && c->start <= nm->v[i].start && nm->v[i].start < c->end && c->start > p->start;
        if (other) { i++; continue; }
        page_t a = nm->v[i].start > start ? nm->v[i].start : start, b = nm->v[i].end < end ? nm->v[i].end : end;
        if (nmem_unmap(mem, a, b - a) < 0) break;
        i = vfind(nm, b);
    }
    if (p->start == start) p->start = end; else p->end = start;
    if (p->start >= p->end) {
        size_t i = p - nm->paper;
        memmove(p, p + 1, (--nm->npaper - i) * sizeof *p);
    }
    return true;
}

static bool on_paper(struct nmem *nm, page_t page) {
    for (size_t i = 0; i < nm->npaper; i++)
        if (nm->paper[i].start <= page && page < nm->paper[i].end) return true;
    return false;
}

int nmem_set_flags(struct mem *mem, page_t start, pages_t pages, int flags) {
    struct nmem *nm = mem->nm;
    if (start % HOST_PAGES) return _EINVAL;
    page_t end = start + HOST_ROUND(pages);
    for (page_t p = start; p < end; ) {
        struct vma *v = vat(nm, p);
        if (!v && on_paper(nm, p)) {
            size_t i = vfind(nm, p);
            page_t next = i < nm->n && nm->v[i].start < end ? nm->v[i].start : end;
            if ((flags & P_RWX) && paper_claim(mem, p, next - p) < 0) return _ENOMEM;
            p = next;
            continue;
        }
        if (!v) return _ENOMEM;
        if ((flags & P_WRITE) && ((v->flags & P_NO_SHARED_WRITE) || v->data->common)) return _EACCES;
        p = v->end;
    }
    if (flags & P_WRITE) drop_modules(mem, ADDR(start), ADDR(end));   // text relocations or a debugger
    if (!vsplit(nm, start) || !vsplit(nm, end)) return _ENOMEM;
    for (size_t i = vfind(nm, start); i < nm->n && nm->v[i].start < end; i++) {
        struct vma *v = &nm->v[i];
        unsigned next = (flags & P_RWX) | (v->flags & ~P_RWX);
        if (next == v->flags) continue;
        if ((next ^ v->flags) & P_EXEC) asbestos_invalidate_range(mem->mmu.asbestos, v->start, v->end);
        if (host_prot(next) != host_prot(v->flags) && !v->data->common) {
            // native text keeps its executable mapping
            page_t p = v->start;
            while (p < v->end) {
                page_t q = p;
                bool text = native_page_kind(ADDR(p)) != 0 || code_at(p);
                while (q < v->end && (native_page_kind(ADDR(q)) != 0 || code_at(q)) == text) q += HOST_PAGES;
                if (text && (next & P_WRITE)) { printk("CODE: in the way at %#llx\n", (unsigned long long) ADDR(p)); return _ENOMEM; }
                if (!text && mprotect((void *) ADDR(p), ADDR(q - p), host_prot(next)) < 0) return errno_map();
                p = q;
            }
        }
        v->flags = next;
    }
    // merge plain anonymous neighbours again
    for (size_t i = vfind(nm, start ? start - 1 : 0); i + 1 < nm->n && nm->v[i].start <= end; ) {
        struct vma *a = &nm->v[i], *b = a + 1;
        if (a->end == b->start && a->flags == b->flags && a->data == b->data && b->offset == a->offset + ADDR(a->end - a->start)) {
            a->end = b->end;
            data_release(b->data);
            memmove(b, b + 1, (nm->n - i - 2) * sizeof *b);
            nm->n--;
        } else i++;
    }
    nm->last = 0;
    changed(mem);
    return 0;
}

int nmem_discard(struct mem *mem, page_t start, pages_t pages) {
    struct nmem *nm = mem->nm;
    page_t end = start + (pages & ~(pages_t) (HOST_PAGES - 1));
    if (start % HOST_PAGES) return _EINVAL;
    for (size_t i = vfind(nm, start); i < nm->n && nm->v[i].start < end; i++) {
        struct vma *v = &nm->v[i];
        if (!(v->flags & P_ANONYMOUS) || (v->flags & P_SHARED) || v->data->fd) continue;
        page_t a = v->start > start ? v->start : start, b = v->end < end ? v->end : end;
        if (v->flags & P_EXEC) asbestos_invalidate_range(mem->mmu.asbestos, a, b);
        if (!host_put(a, b, host_prot(v->flags), NOTHING)) return errno_map();
    }
    return 0;
}

// Handles of the graphics driver point into the app's own heap, and the guest's
// Vulkan loader keeps a pointer in them. Native code just does that; the same
// code must not fail when it is interpreted, as it is until it was translated.
static bool driver_memory(struct mem *mem, uint64_t addr) {
    if (!(addr >> 32) || !gpu_in_use(mem)) return false;
    vm_address_t at = addr; vm_size_t len = 0; vm_region_extended_info_data_t info;
    mach_msg_type_number_t count = VM_REGION_EXTENDED_INFO_COUNT; mach_port_t object = MACH_PORT_NULL;
    if (vm_region_64(mach_task_self(), &at, &len, VM_REGION_EXTENDED_INFO, (vm_region_info_t) &info, &count, &object) != KERN_SUCCESS) return false;
    return at <= addr && (info.protection & (VM_PROT_READ | VM_PROT_WRITE)) == (VM_PROT_READ | VM_PROT_WRITE) &&
        info.user_tag >= VM_MEMORY_MALLOC && info.user_tag <= VM_MEMORY_MALLOC_MEDIUM;
}

void *nmem_ptr(struct mem *mem, addr_t addr, int type) {
    struct vma *v = vat(mem->nm, PAGE(addr));
    if (!v) return (type == MEM_READ || type == MEM_WRITE) && driver_memory(mem, addr) ? (void *) (uintptr_t) addr : NULL;
    if (type == MEM_EXEC) { if (!(v->flags & P_EXEC)) return NULL; }
    else if (type == MEM_READ) { if (!(v->flags & P_RWX)) return NULL; }
    else if (type == MEM_WRITE) {
        if (!(v->flags & P_WRITE)) return NULL;
        if (v->flags & P_EXEC) asbestos_invalidate_page(mem->mmu.asbestos, PAGE(addr));
    } else {                               // ptrace may write anywhere private
        if (v->flags & P_SHARED || !(v->flags & P_RWX) || elsewhere(v->data)) return NULL;
        drop_modules(mem, addr & ~(uint64_t) (NP_PAGE - 1), (addr & ~(uint64_t) (NP_PAGE - 1)) + NP_PAGE);
        if (mprotect((void *) (addr & ~(uint64_t) (NP_PAGE - 1)), NP_PAGE, PROT_READ | PROT_WRITE) < 0) return NULL;
        asbestos_invalidate_page(mem->mmu.asbestos, PAGE(addr));
    }
    return (void *) (uintptr_t) addr;
}

// ---- files and modules -------------------------------------------------------

// Native text goes away when anything replaces part of it; what remains of
// the image is then ordinary interpreted code again.
static void drop_modules(struct mem *mem, uint64_t start, uint64_t end) {
    struct nmem *nm = mem->nm;
    for (size_t i = 0; i < nm->nmods; ) {
        const struct np_mod *m = nm->mods[i].mod;
        uint64_t base = nm->mods[i].base;
        if (start >= base + m->text_end || end <= base + m->text_start) { i++; continue; }
        nm->mods[i] = nm->mods[--nm->nmods];
        size_t len = m->text_end - m->text_start;
        bool partial = start > base + m->text_start || end < base + m->text_end;
        uint32_t *t = partial ? mmap((void *) (base + m->text_start), len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) : NULL;
        memset(&native_map[(base + m->text_start) >> NATIVE_PAGE_BITS], 0, len >> NATIVE_PAGE_BITS);
        if (partial) {
            if (t == MAP_FAILED) die("signed code cannot be replaced in part");
            code_forget(m, base);
            const void *view = native_text_view(m);
            if (!view) die("no address space to restore a module");
            memcpy(t, view, len);
            for (size_t k = 0; k < len / 4; k++) t[k] = native_original_insn(m, m->text_start + (uint32_t) k * 4, t[k]);
        }
        if (partial) mprotect(t, len, PROT_READ);
        if (m->stub_end != m->stub_start) {
            memset(&native_map[(base + m->stub_start) >> NATIVE_PAGE_BITS], 0, (m->stub_end - m->stub_start) >> NATIVE_PAGE_BITS);
            // Stubs inside the caller's range stay claimed; the caller replaces or unmaps them.
            if (start >= base + m->stub_end || end <= base + m->stub_start) {
                settle_pending(nm, PAGE(base + m->stub_start), PAGE(base + m->stub_end));
                vdrop(mem, PAGE(base + m->stub_start), PAGE(base + m->stub_end));
                give_back(nm, PAGE(base + m->stub_start), PAGE(base + m->stub_end));
            }
        }
    }
}

static bool module_room(struct nmem *nm) {
    if (nm->nmods < nm->modcap) return true;
    // Signal handlers of other threads read this array without a lock, so
    // an outgrown one is never freed (at most as much again as the last).
    size_t cap = nm->modcap ? nm->modcap * 2 : 128;
    struct module *n = malloc(cap * sizeof *n);
    if (!n) return false;
    if (nm->nmods) memcpy(n, nm->mods, nm->nmods * sizeof *n);
    __atomic_store_n(&nm->mods, n, __ATOMIC_RELEASE); nm->modcap = cap;
    return true;
}

static void add_module(struct mem *mem, struct fd *fd, page_t start, pages_t pages, off_t offset) {
    struct nmem *nm = mem->nm;
    off_t at;
    const struct np_mod *m = native_find_at(fd, offset, &at);
    if (!m) return;
    offset -= at;
    uint64_t base = ADDR(start) - offset + m->text_off - m->text_start;
    if (base + m->text_start < ADDR(start) || base + m->text_end > ADDR(start + pages)) return;
    if (in_room(start)) { printk("CODE: %s is in the room for data\n", code_name); return; }
    if (!module_room(nm)) return;
    page_t s = PAGE(base + m->stub_start), e = PAGE(base + m->stub_end);
    if (s != e) {
        // Inaccessible memory there is the reservation the linker made for the image.
        size_t i = vfind(nm, s);
        while (i < nm->n && nm->v[i].start < e && !(nm->v[i].flags & P_RWX) && (nm->v[i].flags & P_ANONYMOUS)) i++;
        if ((i < nm->n && nm->v[i].start < e) || !code_is(s, e, m, base) || !own(nm, s, e) || !vdrop(mem, s, e)) {
            printk("NATIVE: no room for stubs at %#llx\n", (unsigned long long) ADDR(s));
            return;
        }
        if (add(mem, s, e - s, 0, P_READ | P_EXEC) < 0) return;
        vat(nm, s)->data->name = "[native]";
    }
    if (place_code(m, base) < 0) {
        printk("NATIVE: mapping text failed: %s\n", strerror(errno));
        die("lost a guest mapping");
    }
    nm->mods[nm->nmods++] = (struct module) {m, base};
    if (nm->expect.mod == m) {
        const page_t first = nm->expect.start, last = first + nm->expect.pages;
        nm->expect.mod = NULL;
        if (PAGE(base) == first) {
            bool whole = true;
            for (page_t p = first; p < last && whole; ) {
                const size_t i = vfind(nm, p);
                if (i < nm->n && nm->v[i].start <= p) { p = nm->v[i].end; continue; }
                const page_t next = i < nm->n && nm->v[i].start < last ? nm->v[i].start : last;
                whole = within(p, next, nm->pend, nm->pend_end);
                p = next;
            }
            pthread_mutex_lock(&code_lock);
            const size_t i = FIRST_AFTER(images, nimages, first);
            if (whole && (i == nimages || images[i].start >= last)) INSERT(images, nimages, images_cap, (struct image) {first, last, m, nm});
            pthread_mutex_unlock(&code_lock);
        } else if (PAGE(base) > first && PAGE(base) < first + LINKER_ALIGN && steady) {
            steady = false;
            printk("CODE: the linker chooses places at random; code cannot be used again\n");
        }
    }
}

static bool plain_memory(struct mem *mem, uint64_t addr, uint64_t size) {
    for (page_t p = PAGE(addr); p < PAGE(addr + size); ) {
        struct vma *v = vat(mem->nm, p);
        if (!v || !(v->flags & P_READ) || !(v->flags & P_ANONYMOUS) || (v->flags & P_SHARED) || v->data->common || elsewhere(v->data)) return false;
        p = v->end;
    }
    return true;
}

bool nmem_can_publish(struct mem *mem, uint64_t addr, uint64_t size) {
    read_wrlock(&mem->lock);
    bool ok = plain_memory(mem, addr, size);
    read_wrunlock(&mem->lock);
    return ok;
}

int nmem_publish(struct mem *mem, const struct np_mod *mod, uint64_t addr, uint64_t size) {
    struct nmem *nm = mem->nm;
    if (!plain_memory(mem, addr, size)) return _EFAULT;   // changed while it was signed
    if (in_room(PAGE(addr))) { nm->makes_code = true; printk("CODE: made by %s (%d) in the room for data\n", current->comm, current->tgid); return _EACCES; }
    int err = nmem_set_flags(mem, PAGE(addr), PAGE(size), P_READ | P_EXEC);
    if (err < 0) return err;
    drop_modules(mem, addr, addr + size);  // published in smaller parts before
    if (!module_room(nm)) return _ENOMEM;
    if (!code_is(PAGE(addr), PAGE(addr + size), mod, addr) || place_code(mod, addr) < 0) { // nothing changed then, and the caller can do without
        err = errno_map();
        nmem_set_flags(mem, PAGE(addr), PAGE(size), P_RWX);
        return err;
    }
    nm->mods[nm->nmods++] = (struct module) {mod, addr};
    return 0;
}

int nmem_map_file(struct mem *mem, struct fd *fd, page_t start, pages_t pages, off_t offset, unsigned flags) {
    pages = HOST_ROUND(pages);
    if (offset % NP_PAGE) return _EINVAL;
    int err = prepare(mem, start, pages);
    if (err < 0) return err;
    bool shared = flags & P_SHARED;
    if (any_code(start, start + pages)) {  // has to be that of this file
        off_t at;
        const struct np_mod *m = native_find_at(fd, offset, &at);
        if (!m || (flags & P_WRITE) || shared || !code_is(start, start + pages, m, ADDR(start) - (offset - at) + m->text_off - m->text_start)) {
            in_the_way(mem, start, start + pages, __LINE__);
            host_put(start, start + pages, PROT_NONE, NOTHING);
            add(mem, start, pages, 0, P_ANONYMOUS);
            return _ENOMEM;
        }
    }
    if (!host_put(start, start + pages, host_prot(flags), shared ? MAP_SHARED : MAP_PRIVATE, fd->real_fd, offset, __LINE__)) {
        err = errno_map();
        // The old contents are gone; leave an inaccessible mapping, still owned.
        host_put(start, start + pages, PROT_NONE, NOTHING);
        add(mem, start, pages, 0, P_ANONYMOUS);
        return err;
    }
    if ((err = add(mem, start, pages, 0, flags)) < 0) return err;
    char name[MAX_PATH] = "";
    if ((flags & P_EXEC) && fd->mount) generic_getpath(fd, name);
    code_name = name;
    if ((flags & P_EXEC) && !(flags & P_WRITE) && !shared) add_module(mem, fd, start, pages, offset);
    code_name = "";
    return 0;
}

// Is all memory from a up to b accessible, so that they can be on one stack?
bool nmem_one_piece(struct mem *mem, uint64_t a, uint64_t b) {
    if (!mem->nm) return b - a < 1 << 20;
    read_wrlock(&mem->lock);
    bool one = true;
    for (page_t p = PAGE(a); one && p <= PAGE(b - 1); ) {
        struct vma *v = vat(mem->nm, p);
        one = v && (v->flags & P_WRITE);
        if (one) p = v->end;
    }
    read_wrunlock(&mem->lock);
    return one;
}

bool nmem_module_at(struct mem *mem, uint64_t addr, const struct np_mod **mod, uint64_t *base) {
    struct nmem *nm = mem->nm;
    if (!nm) return false;
    // Asked by signal handlers, hundreds of thousands of times.
    _Atomic uint16_t *hint = &nm->mod_hint[addr >> 16 & 63];
    size_t n = nm->nmods, first = atomic_load_explicit(hint, memory_order_relaxed);
    for (size_t k = 0; k <= n; k++) {
        size_t i = k ? k - 1 : first;
        if (i >= n) continue;
        const struct np_mod *m = nm->mods[i].mod;
        uint64_t b = nm->mods[i].base;
        if ((addr >= b + m->text_start && addr < b + m->text_end) || (addr >= b + m->stub_start && addr < b + m->stub_end)) {
            *mod = m; *base = b;
            if (k) atomic_store_explicit(hint, (uint16_t) i, memory_order_relaxed);
            return true;
        }
    }
    return false;
}

uint32_t nmem_fix_insn(struct mem *mem, addr_t addr, uint32_t insn) {
    if ((insn >> 26 & 31) != 5 && insn != NP_TRAP_INSN) return insn;
    if (mem->nm) {
        const struct np_mod *m; uint64_t base;
        if (native_page_kind(addr) == NATIVE_TEXT && nmem_module_at(mem, addr, &m, &base))
            return native_original_insn(m, (uint32_t) (addr - base), insn);
        return insn;
    }
    struct pt_entry *e = mem_pt(mem, PAGE(addr));
    if (!e || !e->data->native_mod) return insn;
    return native_original_insn(e->data->native_mod, e->data->native_mod->text_start + (uint32_t) (e->offset + PGOFFSET(addr)), insn);
}

// ---- fork ------------------------------------------------------------------

void nmem_copy_free(void *at, uint64_t size) {
    const page_t start = PAGE((uint64_t) at);
    if (in_room(start)) room_give(start, start + PAGE(size), __LINE__);
    else munmap(at, size);
}

static int child_map(struct mem *dst, struct vma *v, page_t a, page_t b, const struct np_mod *mod, size_t text_offset) {
    struct data *d;
    size_t offset = v->offset + ADDR(a - v->start);
    void *host;
    if (mod) {
        const char *view = native_text_view(mod);
        if (!view) return _ENOMEM;
        host = (char *) view + text_offset;
        d = new_data(a, b - a, 0);
        if (!d) return _ENOMEM;
        d->data = (char *) view;
        d->native_mod = mod;
        offset = text_offset;
        d->identity = true;                // nothing to unmap
    } else {
        bool shared = v->flags & P_SHARED;
        // A Java heap is one piece, for which there may be no other place.
        const page_t room = room_take(b - a);
        vm_address_t to = room == BAD_PAGE ? 0 : ADDR(room);
        vm_prot_t cur, max;
        if (vm_remap(mach_task_self(), &to, ADDR(b - a), 0, room == BAD_PAGE ? VM_FLAGS_ANYWHERE : VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                mach_task_self(), ADDR(a), !shared, &cur, &max, VM_INHERIT_NONE) != KERN_SUCCESS) {
            if (room != BAD_PAGE) room_give(room, room + (b - a), __LINE__);
            return _ENOMEM;
        }
        host = (void *) to;
        // Guest protections are enforced by the page table from here on.
        if (!shared) mprotect(host, ADDR(b - a), PROT_READ | PROT_WRITE);
        else if (v->flags & P_RWX) mprotect(host, ADDR(b - a), host_prot(v->flags));
        d = new_data(a, b - a, 0);
        if (!d) { nmem_copy_free(host, ADDR(b - a)); return _ENOMEM; }
        d->data = (char *) host - offset;
        d->host_base = host;
        d->host_size = ADDR(b - a);
        if (shared && !v->data->fd) { d->share = v->data->share ? v->data->share : v->data; d->share->refcount++; }
    }
    d->mapping_offset = v->data->mapping_offset;
    d->file_offset = v->data->file_offset;
    d->name = v->data->name;
    if (v->data->fd) d->fd = fd_retain(v->data->fd);
    if (v->data->memfd_maywrite) {
        lock(&d->fd->memfd->lock); d->fd->memfd->maywrite_maps++; unlock(&d->fd->memfd->lock);
        d->memfd_maywrite = true;
    }
    d->refcount = 0;
    pt_fill(dst, a, b - a, d, offset, v->flags);
    return 0;
}

int nmem_fork(struct mem *src, struct mem *dst) {
    struct nmem *nm = src->nm;
    for (size_t i = 0; i < nm->n; i++) {
        struct vma *v = &nm->v[i];
        if (v->data->name && !strcmp(v->data->name, "[native]")) continue;
        if (!(v->flags & P_RWX) && (v->flags & P_ANONYMOUS)) {
            pt_map_lazy(dst, v->start, v->end - v->start, v->flags);
            continue;
        }
        page_t p = v->start;
        while (p < v->end) {
            const struct np_mod *m = NULL; uint64_t base = 0;
            page_t q = p;
            if (native_page_kind(ADDR(p)) == NATIVE_TEXT && nmem_module_at(src, ADDR(p), &m, &base)) {
                q = PAGE(base + m->text_end);
                if (q > v->end) q = v->end;
                int err = child_map(dst, v, p, q, m, ADDR(p) - (base + m->text_start));
                if (err < 0) return err;
            } else {
                while (q < v->end && native_page_kind(ADDR(q)) != NATIVE_TEXT) q += HOST_PAGES;
                int err = child_map(dst, v, p, q, NULL, 0);
                if (err < 0) return err;
            }
            p = q;
        }
    }
    changed(dst);
    return 0;
}
