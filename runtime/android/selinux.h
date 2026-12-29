// SELinux as Android's programs see it: contexts are kept and handed out, and
// every access is allowed (the app is the sandbox). There is no policy.
#ifndef ANDROID_SELINUX_H
#define ANDROID_SELINUX_H
#include "fs/proc.h"
struct task;
struct fd;
extern struct proc_dir_entry selinux_root;            // /sys/fs/selinux
extern struct proc_children selinux_attr_children;    // /proc/PID/attr
#define SELINUX_XATTR "security.selinux"
const char *selinux_file_label(const char *path, mode_t_ mode);
const char *selinux_task_label(pid_t_ pid);
void selinux_exec(struct task *task);
#endif
