// Loads a compiled file like ART does without the linker, in one process after another, and
// prints where: with native code (LX_PACKS, -f <root>) the place has to be used again.
#include <assert.h>
#include <elf.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#define UP(x) (((x) + 16383) & ~16383ull)
static void *load(const char *path) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    Elf64_Ehdr eh; Elf64_Phdr ph[32];
    assert(fd >= 0 && pread(fd, &eh, sizeof eh, 0) == sizeof eh && eh.e_phnum <= 32);
    assert(pread(fd, ph, eh.e_phnum * sizeof *ph, eh.e_phoff) == (ssize_t) (eh.e_phnum * sizeof *ph));
    uint64_t size = 0;
    for (int i = 0; i < eh.e_phnum; i++) if (ph[i].p_type == PT_LOAD && ph[i].p_vaddr + ph[i].p_memsz > size) size = ph[i].p_vaddr + ph[i].p_memsz;
    char *base = mmap(NULL, UP(size), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(base != MAP_FAILED);
    for (int i = 0; i < eh.e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        const int prot = (ph[i].p_flags & PF_R ? PROT_READ : 0) | (ph[i].p_flags & PF_W ? PROT_WRITE : 0) | (ph[i].p_flags & PF_X ? PROT_EXEC : 0);
        const uint64_t in = ph[i].p_vaddr % 16384, file = ph[i].p_filesz ? UP(ph[i].p_filesz + in) : 0, all = UP(ph[i].p_memsz + in);
        char *at = base + ph[i].p_vaddr - in;
        if (file) assert(mmap(at, file, prot, MAP_PRIVATE | MAP_FIXED, fd, ph[i].p_offset - in) == at);
        if (all > file) assert(mmap(at + file, all - file, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == at + file);
        if (file && (prot & PROT_READ) && !(prot & PROT_EXEC)) { char want[64]; const size_t n = ph[i].p_filesz < 64 ? ph[i].p_filesz : 64; assert(pread(fd, want, n, ph[i].p_offset) == (ssize_t) n && !memcmp(want, base + ph[i].p_vaddr, n)); }
    }
    close(fd);
    return base;
}
int main(int argc, char **argv) {
    assert(argc > 1);
    if (argc > 2) { printf("%p\n", load(argv[1])); fflush(stdout); sleep(atoi(argv[2])); return 0; }
    // Two at once need two places; those after them none.
    for (int round = 0; round < 10; round++) {
        for (int i = 0; i < 2; i++) if (!fork()) { execl(argv[0], argv[0], argv[1], "1", NULL); _exit(1); }
        int status; while (wait(&status) > 0) assert(!status);
    }
    puts("artload ok");
}
