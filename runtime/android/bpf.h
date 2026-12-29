#ifndef ANDROID_BPF_H
#define ANDROID_BPF_H
int_t sys_bpf(int_t cmd, addr_t attr, uint_t size);
extern const struct fs_ops bpffs;
#endif
