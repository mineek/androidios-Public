// Identity mapped guest address spaces: guest address == host address.
// kernel/memory.c forwards here whenever mem->nm is set.
#ifndef NATIVE_MEM_H
#define NATIVE_MEM_H
#include "kernel/memory.h"

struct np_mod;
struct nmem;

int nmem_init(struct mem *mem);
void nmem_destroy(struct mem *mem);
struct pt_entry *nmem_pt(struct mem *mem, page_t page);
void nmem_next_page(struct mem *mem, page_t *page);
bool nmem_is_hole(struct mem *mem, page_t start, pages_t pages);
struct common;
page_t nmem_map_common(struct mem *mem, struct fd *fd, pages_t pages, off_t offset, unsigned flags);
void nmem_common_put(struct common *common);
page_t nmem_reserve_paper(struct mem *mem, pages_t pages);
page_t nmem_reserve_start(struct mem *mem, pages_t pages, pages_t head);
bool nmem_unmap_paper(struct mem *mem, page_t start, pages_t pages);
page_t nmem_find_hole(struct mem *mem, pages_t pages);
page_t nmem_find_hole_for_data(struct mem *mem, pages_t pages, bool written);
// Writes to the log what happened to an address.
void nmem_history(uint64_t at);
void nmem_space(uint64_t *left, uint64_t *largest);
bool nmem_tight(uint64_t len);
bool nmem_has_java(struct mem *mem);    // it has the range of a Java heap
void nmem_code_counts(unsigned *all, unsigned *unused, uint64_t *bytes);
// For the linker, which has its object in x19. BAD_PAGE if it is not that.
void nmem_steady_linker(struct cpu_state *cpu);
void nmem_copy_free(void *at, uint64_t size);
page_t nmem_find_library(struct mem *mem, uint64_t object, pages_t pages, pages_t *given);
int nmem_map(struct mem *mem, page_t start, pages_t pages, void *memory, size_t offset, unsigned flags);
int nmem_map_nothing(struct mem *mem, page_t start, pages_t pages, unsigned flags);
// List memory the host maps itself, such as the GPU's.
int nmem_map_foreign(struct mem *mem, page_t start, pages_t pages);
int nmem_unmap(struct mem *mem, page_t start, pages_t pages);
int nmem_set_flags(struct mem *mem, page_t start, pages_t pages, int flags);
int nmem_discard(struct mem *mem, page_t start, pages_t pages);
void *nmem_ptr(struct mem *mem, addr_t addr, int type);
void nmem_page_counts(struct mem *mem, unsigned long *mapped, unsigned long *shared, unsigned long *anonymous);
// fork: give dst (an ordinary, interpreted address space) a snapshot of src.
int nmem_fork(struct mem *src, struct mem *dst);

// Map part of a host file; adds native text when the file is in a pack.
int nmem_map_file(struct mem *mem, struct fd *fd, page_t start, pages_t pages, off_t offset, unsigned flags);
// Replace finished code in private anonymous memory by its signed copy.
struct np_mod;
bool nmem_can_publish(struct mem *mem, uint64_t addr, uint64_t size);
int nmem_publish(struct mem *mem, const struct np_mod *mod, uint64_t addr, uint64_t size);
// A hole for an ELF image, with room for its stubs if it is precompiled.
// For a loader other than the linker, by the file it has open. BAD_PAGE if there is none.
page_t nmem_find_open_file(struct mem *mem, pages_t pages);
page_t nmem_find_hole_for_file(struct mem *mem, struct fd *fd, pages_t pages, bool run);
// Keep [start, start+pages) for brk to grow into.
void nmem_reserve_brk(struct mem *mem, page_t start, pages_t pages);
// The module whose text or stubs contain addr. Takes no locks; only for the
// thread that is executing there.
bool nmem_one_piece(struct mem *mem, uint64_t a, uint64_t b);
bool nmem_module_at(struct mem *mem, uint64_t addr, const struct np_mod **mod, uint64_t *base);
// Undo elfpack's patch in a fetched instruction.
uint32_t nmem_fix_insn(struct mem *mem, addr_t addr, uint32_t insn);
#endif
