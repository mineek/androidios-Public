#ifndef KERNEL_SECCOMP_H
#define KERNEL_SECCOMP_H
#include "misc.h"
struct seccomp_filter;
struct cpu_state;
struct task;
enum seccomp_verdict { SECCOMP_GOES_ON, SECCOMP_ANSWERED /* what x0 says, or a signal */ };
// Is this call sure to go on, whatever its arguments?
bool seccomp_allows(unsigned nr);
enum seccomp_verdict seccomp_check(struct cpu_state *cpu, unsigned nr);
struct seccomp_filter *seccomp_retain(struct seccomp_filter *f);
void seccomp_release(struct seccomp_filter *f);
int_t sys_seccomp(dword_t op, dword_t flags, addr_t args);
int_t seccomp_prctl(dword_t mode, addr_t args);
int seccomp_mode(struct task *t);
#endif
