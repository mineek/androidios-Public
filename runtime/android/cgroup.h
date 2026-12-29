// The cgroup v2 tree at /sys/fs/cgroup: it groups, kills and freezes processes.
// There are no controllers, so nothing is limited or accounted.
#ifndef ANDROID_CGROUP_H
#define ANDROID_CGROUP_H
#include "kernel/fs.h"
struct tgroup;
struct proc_data;
extern const struct fs_ops cgroupfs;
void cgroup_exit(struct tgroup *group);     // all its threads are gone; pids_lock is held
void cgroup_show(struct tgroup *group, struct proc_data *buf);    // /proc/PID/cgroup
#endif
