#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/init.h"
#include "kernel/task.h"
#include "fs/lxdisplay.h"
#include "fs/path.h"
#include "fs/sock.h"
#include "android/boot.h"
#include "gpu/gpu.h"
#include "native/native.h"
#include "Boot.h"
#include <TargetConditionals.h>
#if TARGET_OS_IOS && !TARGET_OS_SIMULATOR
#include <dispatch/dispatch.h>
#include "platform/platform.h"
#include "platform/guest_memory.h"

// iOS can end the whole guest at its dirty memory limit without a system
// memory warning. Sample independently of mmap: touching an existing heap
// or allocating Metal buffers also counts. Allow time for each exit.
static void check_memory(void *context) {
    const uint64_t left = platform_app_remaining();
    const unsigned threads = task_thread_count();
    const int level = pressure_min_adj(left, threads);
    static int previous;
    if (level && level != previous)
        printk("MEMORY: %llu MB left, %u threads, looking for adj >= %d\n", (unsigned long long) (left >> 20), threads, level);
    previous = level;
    static unsigned cooldown;
    const unsigned ms = pressure_check_ms(left, threads);
    if (!level) cooldown = 0;
    else if (!cooldown || left < (256ull << 20) || threads >= IOS_THREAD_PRESSURE - 16) {
        reclaim_background_app(left, threads);
        cooldown = level == ABOVE_PERCEPTIBLE_ADJ ? 50 : 100;
    }
    cooldown = cooldown > ms ? cooldown - ms : 0;
    dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, ms * NSEC_PER_MSEC),
        dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), context, check_memory);
}
#endif

static void (*halted)(void);
static void on_halt(int UNUSED(status)) { if (halted) halted(); }

static char message[256];
static const char *failed(const char *what, int err) {
    snprintf(message, sizeof message, "%s failed (%d)", what, err);
    return message;
}

const char *boot_native_status(void) { return native_status(); }

const char *boot_android(const struct boot_config *c) {
    int err;
    // Without the packs everything still works, just interpreted.
    native_init(c->packs, c->index);
    gpu_init(c->gpu);
    if ((err = mount_root(&fakefs, c->root)) < 0) return failed("Opening the file system", err);
    if ((err = become_first_process()) < 0) return failed("Creating the first process", err);
#if TARGET_OS_IOS && !TARGET_OS_SIMULATOR
    task_thread_limit = IOS_GUEST_THREADS;
#elif TARGET_OS_OSX
    if ((err = android_mac_adb()) < 0) return failed("Configuring local ADB", err);
#endif
    if ((err = android_prepare(c->reduced_resolution, c->refresh_hz, c->desktop_dpi)) < 0) return failed("Preparing the file system", err);
    static const struct lx_host host;
    lx_display_init(&host);
    sock_tmp_prefix = strdup(c->socket_prefix);
    halted = c->halted;
    halt_hook = on_halt;
    for (int i = 0; i < 3; i++) {
        struct fd *fd = generic_open("/dev/null", O_RDWR_, 0);
        if (IS_ERR(fd)) return failed("Opening /dev/null", (int) PTR_ERR(fd));
        if ((err = f_install(fd, 0)) < 0) return failed("Opening /dev/null", err);
    }
    static const char argv[] = "/system/bin/init\0second_stage\0", envp[] = "PATH=/product/bin:/system/bin:/vendor/bin\0";
    if ((err = do_execve("/system/bin/init", 2, argv, envp)) < 0) return failed("Starting Android", err);
    if ((err = task_start(current)) < 0) return failed("Starting Android", err);
#if TARGET_OS_IOS && !TARGET_OS_SIMULATOR
    check_memory(NULL);
#endif
    return NULL;
}
