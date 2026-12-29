#ifndef FS_FUSE_H
#define FS_FUSE_H
#include "fs/dev.h"
#define MISC_MAJOR 10
#define FUSE_MINOR 229
struct mount;
extern struct dev_ops fuse_dev;
extern const struct fs_ops fusefs;
void fuse_abort(struct mount *mount);      // all that waits, and everything from now on, fails
#endif
