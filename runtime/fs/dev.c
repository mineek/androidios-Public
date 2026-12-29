#include "kernel/errno.h"
#include "fs/fd.h"
#include "fs/dev.h"
#include "fs/mem.h"
#include "fs/tty.h"
#include "fs/dyndev.h"
#include "fs/devices.h"
#include "fs/dmabuf.h"
#include "fs/drm.h"
#include "fs/fuse.h"
#include "android/binder.h"
#include "android/input.h"
#include "android/network.h"
#include "android/packages.h"
#include "android/web.h"

extern struct dev_ops gpu_dev;
#include "graphics/guest_gpu.h"

struct dev_ops *block_devs[256] = {
    // no block devices yet
};
struct dev_ops *char_devs[256] = {
    [MEM_MAJOR] = &mem_dev,
    [LR_UDMABUF_MAJOR] = &software_udmabuf_dev,
    [LR_DRM_MAJOR] = &software_drm_dev,
    [LR_GPU_MAJOR] = &gpu_dev,
    [TTY_CONSOLE_MAJOR] = &tty_dev,
    [TTY_ALTERNATE_MAJOR] = &tty_dev,
    [TTY_PSEUDO_MASTER_MAJOR] = &tty_dev,
    [TTY_PSEUDO_SLAVE_MAJOR] = &tty_dev,
    [TTY_BLE_MAJOR] = &tty_dev,
    [TTY_MIDI_MAJOR] = &tty_dev,
    [DYN_DEV_MAJOR] = &dyn_dev_char,
    [BINDER_MAJOR] = &binder_dev,
    [INPUT_MAJOR] = &input_dev,
};

int dev_open(int major, int minor, int type, struct fd *fd) {
    struct dev_ops *dev = (type == DEV_BLOCK ? block_devs : char_devs)[major];
    if (type == DEV_CHAR && major == MISC_MAJOR && minor == FUSE_MINOR) dev = &fuse_dev;
    if (type == DEV_CHAR && major == MISC_MAJOR && minor == NETWORK_MINOR) dev = &network_dev;
    if (type == DEV_CHAR && major == MISC_MAJOR && minor == PACKAGES_MINOR) dev = &packages_dev;
    if (type == DEV_CHAR && major == MISC_MAJOR && minor == WEB_MINOR) dev = &web_dev;
    if (dev == NULL)
        return _ENXIO;
    fd->ops = &dev->fd;
    if (!dev->open)
        return 0;
    int err = dev->open(major, minor, fd);
    // It does not close what it did not open.
    static const struct fd_ops nothing;
    if (err < 0) fd->ops = &nothing;
    return err;
}
