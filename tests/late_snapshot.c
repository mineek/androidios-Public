// macOS: cc -O2 -Wl,-dead_strip -DGUEST_ARM64=1 -Iruntime tests/late_snapshot.c -o build/late_snapshot && build/late_snapshot
#include <assert.h>
#include "native/late.c"

// Translation can change headers, and Android can replace/truncate the
// original while its code is being read. Check both sides of that boundary.
static void check_snapshot(int fd, off_t size) {
    assert(!ftruncate(fd, size));
    assert(pwrite(fd, "A", 1, 0) == 1);
    assert(pwrite(fd, "Z", 1, size - 1) == 1);
    struct snapshot input = load_file(fd, size);
    assert(input.data && input.data[0] == 'A');
    input.data[0] = 'B';
    char first;
    assert(pread(fd, &first, 1, 0) == 1 && first == 'A');
    assert(!ftruncate(fd, 0));
    assert(input.data[size - 1] == 'Z');
    for (int i = 0; i < 4096; i++) assert(!input.data[size + i]);
    drop_file(input);
    assert(!load_file(fd, size).data);
}

int main(void) {
    strcpy(dir, "build/snapshot.XXXXXX");
    assert(mkdtemp(dir));
    char path[1100];
    snprintf(path, sizeof path, "%s/source", dir);
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0);
    check_snapshot(fd, 1025);
    check_snapshot(fd, (4 << 20) + 1);
    close(fd);
    assert(!unlink(path));
    assert(!rmdir(dir));
}
