#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "kernel/calls.h"
#include "platform/platform.h"
#include "platform/guest_memory.h"
#include "kernel/fs.h"
#include "kernel/init.h"
#include "fs/dev.h"
#include "fs/devices.h"
#include "fs/path.h"
#include "fs/lxdisplay.h"
#include "android/binder.h"
#include "android/input.h"
#include "android/network.h"
#include "android/packages.h"
#include "android/web.h"
#include "fs/fuse.h"
#include "android/bpf.h"
#include "android/boot.h"

static void put(const char *path, const char *text, mode_t_ mode) {
    struct fd *fd = generic_open(path, O_WRONLY_ | O_CREAT_ | O_TRUNC_, mode);
    if (IS_ERR(fd)) return;
    fd->ops->write(fd, text, strlen(text));
    fd_close(fd);
}

// Games choose their threads and the quality of their pictures by these.
static void describe_device(void) {
    char text[24];
    const uint64_t limit = platform_app_memory();
    const long cores = sysconf(_SC_NPROCESSORS_ONLN), max = android_cpu_limit(limit, task_thread_limit);
    snprintf(text, sizeof text, "%ld", cores < 2 ? 2 : cores > max ? max : cores);
    setenv("LINUXRUNNER_CPU_CORES", text, 0);
    snprintf(text, sizeof text, "%u", android_memory_mb(limit));
    setenv("LINUXRUNNER_MEMORY_MB", text, 0);
    printk("DEVICE: %u cores, %s MB for Android, %llu MB app budget\n", platform_guest_cpu_count(),
        getenv("LINUXRUNNER_MEMORY_MB"), (unsigned long long) (limit >> 20));
}

int android_prepare(bool reduced_resolution) {
    describe_device();
    // In low-RAM mode ART defaults to a moving background collector.
    // Our ART must use the same non-moving collector in both states.
    // cgroupfs has no memory controller. Avoid lmkd trying to write
    // memory.low every time it changes an app's priority.
    static const char low_ram[] =
        "on early-init\n"
        "    setprop dalvik.vm.backgroundgctype CMS\n"
        "    setprop ro.config.per_app_memcg false\n"
        "    setprop ro.config.low_ram true\n";
    put("/vendor/etc/init/ios-memory.rc", platform_guest_memory_choice() < (4ull << 30) ? low_ram : "", 0644);
    // Android uses the logical density from vendor/build.prop (460)
    // independently of the physical DPI supplied by the display HAL.
    put("/vendor/etc/init/ios-display.rc", reduced_resolution ?
        "on early-init\n    setprop qemu.sf.lcd_density 345\n" : "", 0644);
    // Memory on a real device, so empty at every boot.
    empty_boot_tmpfs("/dev");
    empty_boot_tmpfs("/linkerconfig");
    generic_mkdirat(AT_PWD, "/dev/binderfs", 0755);
    static const struct { const char *path; int major, minor; } nodes[] = {
        {"/dev/null", MEM_MAJOR, DEV_NULL_MINOR}, {"/dev/zero", MEM_MAJOR, DEV_ZERO_MINOR}, {"/dev/full", MEM_MAJOR, DEV_FULL_MINOR},
        {"/dev/random", MEM_MAJOR, DEV_RANDOM_MINOR}, {"/dev/urandom", MEM_MAJOR, DEV_URANDOM_MINOR}, {"/dev/kmsg", MEM_MAJOR, DEV_KMSG_MINOR},
        {"/dev/tty", TTY_ALTERNATE_MAJOR, DEV_TTY_MINOR}, {"/dev/console", TTY_ALTERNATE_MAJOR, DEV_CONSOLE_MINOR},
        {"/dev/ptmx", TTY_ALTERNATE_MAJOR, DEV_PTMX_MINOR}, {"/dev/linuxios", DYN_DEV_MAJOR, LX_DEV_MINOR},
        {"/dev/binderfs/binder", BINDER_MAJOR, 0}, {"/dev/binderfs/hwbinder", BINDER_MAJOR, 1}, {"/dev/binderfs/vndbinder", BINDER_MAJOR, 2},
    };
    for (unsigned i = 0; i < sizeof nodes / sizeof *nodes; i++) {
        generic_mknodat(AT_PWD, nodes[i].path, S_IFCHR | 0666, dev_make(nodes[i].major, nodes[i].minor));
        generic_setattrat(AT_PWD, nodes[i].path, (struct attr) {.type = attr_mode, .mode = S_IFCHR | 0666}, false);
    }
    generic_mknodat(AT_PWD, "/dev/fuse", S_IFCHR | 0660, dev_make(MISC_MAJOR, FUSE_MINOR));
    generic_mknodat(AT_PWD, "/dev/ios-network", S_IFCHR | 0660, dev_make(MISC_MAJOR, NETWORK_MINOR));
    generic_setattrat(AT_PWD, "/dev/ios-network", (struct attr) {.type = attr_gid, .gid = 1000}, false);     // system
    generic_mknodat(AT_PWD, "/dev/ios-packages", S_IFCHR | 0660, dev_make(MISC_MAJOR, PACKAGES_MINOR));
    generic_setattrat(AT_PWD, "/dev/ios-packages", (struct attr) {.type = attr_gid, .gid = 1000}, false);
    generic_mknodat(AT_PWD, "/dev/ios-web", S_IFCHR | 0666, dev_make(MISC_MAJOR, WEB_MINOR));
    generic_setattrat(AT_PWD, "/dev/ios-web", (struct attr) {.type = attr_mode, .mode = S_IFCHR | 0666}, false);     // every app
    generic_mkdirat(AT_PWD, "/dev/input", 0755);
    for (int i = 0; i < INPUT_DEVICES; i++) {
        char path[30]; snprintf(path, sizeof path, "/dev/input/event%d", i);
        generic_mknodat(AT_PWD, path, S_IFCHR | 0660, dev_make(INPUT_MAJOR, 64 + i));
        generic_setattrat(AT_PWD, path, (struct attr) {.type = attr_mode, .mode = S_IFCHR | 0660}, false);
        generic_setattrat(AT_PWD, path, (struct attr) {.type = attr_gid, .gid = 1004}, false);     // input
    }
    // Cgroups only as far as programs insist on them: moving there does nothing.
    static const char *const controllers[] = {"/dev/cpuset", "/dev/cpuctl", "/dev/blkio"};
    static const char *const groups[] = {"", "/foreground", "/foreground_window", "/background", "/top-app", "/rt", "/system", "/system-background",
        "/restricted", "/dex2oat", "/nnapi-hal", "/camera-daemon", "/audio-app", "/display"};
    for (unsigned c = 0; c < 3; c++)
        for (unsigned g = 0; g < sizeof groups / sizeof *groups; g++) {
            static const char *const files[] = {"", "/tasks", "/cgroup.procs"};
            for (unsigned f = 0; f < 3; f++) {
                char path[100]; snprintf(path, sizeof path, "%s%s%s", controllers[c], groups[g], files[f]);
                if (!f) generic_mkdirat(AT_PWD, path, 0755);
                else generic_mknodat(AT_PWD, path, S_IFCHR | 0666, dev_make(MEM_MAJOR, DEV_NULL_MINOR));
            }
        }
    char cpus[20]; snprintf(cpus, sizeof cpus, "0-%u\n", platform_guest_cpu_count() - 1);
    put("/dev/cpuset/cpus", cpus, 0644);
    put("/dev/cpuset/mems", "0\n", 0644);
    static const char *const dirs[] = {"/dev/pts", "/dev/socket", "/dev/block", "/metadata", "/mnt/user"};
    for (unsigned i = 0; i < sizeof dirs / sizeof *dirs; i++) generic_mkdirat(AT_PWD, dirs[i], 0755);
    do_mount(&procfs, "proc", "/proc", "", 0);
    do_mount(&sysfs, "sysfs", "/sys", "", 0);
    do_mount(&selinuxfs, "selinuxfs", "/sys/fs/selinux", "", 0);
    do_mount(&bpffs, "bpf", "/sys/fs/bpf", "", 0);
    do_mount(&cgroupfs, "cgroup2", "/sys/fs/cgroup", "", 0);
    static const char *const v2[] = {"", "/apps", "/system"};
    for (unsigned i = 0; i < 3; i++) {
        char path[60]; snprintf(path, sizeof path, "/sys/fs/cgroup%s", v2[i]);
        if (i) generic_mkdirat(AT_PWD, path, 0755);
        generic_setattrat(AT_PWD, path, (struct attr) {.type = attr_uid, .uid = 1000}, false);
        generic_setattrat(AT_PWD, path, (struct attr) {.type = attr_gid, .gid = 1000}, false);
    }
    do_mount(&devptsfs, "devpts", "/dev/pts", "", 0);
    // ueventd has nothing to do: these are all the devices there are.
    put("/dev/.coldboot_done", "", 0644);
    return prepare_guest_runtime_dirs();
}
