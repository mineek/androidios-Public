// seccomp: filters (classic BPF programs) that decide about each system call.
//
// A thread's filters are a chain, newest first. All of them run, and the most
// restrictive answer counts. The runtime's own calls (graphics, audio) are not
// Linux's, and not filtered.
#include <stdlib.h>
#include <string.h>
#include "kernel/calls.h"
#include "kernel/task.h"
#include "kernel/signal.h"
#include "kernel/seccomp.h"

#define MAX_INSNS 4096
#define MAX_CHAIN 32768                    // instructions, with 4 more for each filter
#define ARCH_AARCH64 0xc00000b7u
enum { STRICT = 0, FILTER = 1, ACTION_AVAIL = 2, NOTIF_SIZES = 3 };
enum { TSYNC = 1, LOG = 2, SPEC_ALLOW = 4, NEW_LISTENER = 8, TSYNC_ESRCH = 16 };
#define RET_KILL_PROCESS 0x80000000u
#define RET_KILL_THREAD 0u
#define RET_TRAP 0x00030000u
#define RET_ERRNO 0x00050000u
#define RET_TRACE 0x7ff00000u
#define RET_LOG 0x7ffc0000u
#define RET_ALLOW 0x7fff0000u

struct insn { uint16_t code; uint8_t jt, jf; uint32_t k; };
struct call_data { int32_t nr; uint32_t arch; uint64_t pc, args[6]; };
struct seccomp_filter {
    atomic_uint refs;
    struct seccomp_filter *parent;
    unsigned n, total;
    uint64_t allowed[8];                   // calls that this and those before allow whatever their arguments
    struct insn code[];
};

struct seccomp_filter *seccomp_retain(struct seccomp_filter *f) {
    if (f) atomic_fetch_add(&f->refs, 1);
    return f;
}
void seccomp_release(struct seccomp_filter *f) {
    while (f && atomic_fetch_sub(&f->refs, 1) == 1) {
        struct seccomp_filter *parent = f->parent;
        free(f);
        f = parent;
    }
}

// Jumps only go forward, to an instruction that exists, and the last one returns:
// so every program ends.
static bool valid(const struct insn *p, unsigned n) {
    for (unsigned i = 0; i < n; i++) {
        const uint32_t k = p[i].k;
        switch (p[i].code) {
            case 0x20: if (k >= sizeof(struct call_data) || k & 3) return false; break;             // ld [k]
            case 0x80: case 0x81: break;                                                        // ld, ldx #len
            case 0x00: case 0x01: break;                                                        // ld, ldx #k
            case 0x60: case 0x61: case 0x02: case 0x03: if (k >= 16) return false; break;       // M[k]
            case 0x04: case 0x0c: case 0x14: case 0x1c: case 0x24: case 0x2c: case 0x3c:
            case 0x44: case 0x4c: case 0x54: case 0x5c: case 0xa4: case 0xac: case 0x6c: case 0x7c: case 0x84: break;
            case 0x34: if (!k) return false; break;                                             // div #0
            case 0x64: case 0x74: if (k >= 32) return false; break;                             // shifts
            case 0x07: case 0x87: break;                                                        // tax, txa
            case 0x06: case 0x16: break;                                                        // ret
            case 0x05: if (k >= n - i - 1) return false; break;                                 // ja
            case 0x15: case 0x1d: case 0x25: case 0x2d: case 0x35: case 0x3d: case 0x45: case 0x4d:
                if (i + 1 + p[i].jt >= n || i + 1 + p[i].jf >= n) return false;
                break;
            default: return false;
        }
    }
    return p[n - 1].code == 0x06 || p[n - 1].code == 0x16;
}

// looked: set if it reads more than the number of the call.
static uint32_t run(const struct seccomp_filter *f, const struct call_data *d, bool *looked) {
    uint32_t a = 0, x = 0, m[16] = {0};
    for (const struct insn *p = f->code;; p++) {
        const uint32_t k = p->k, v = p->code & 8 ? x : k;
        switch (p->code) {
            case 0x20: memcpy(&a, (const char *) d + k, 4); if (looked && k >= 8) *looked = true; break;
            case 0x80: a = sizeof *d; break;
            case 0x81: x = sizeof *d; break;
            case 0x00: a = k; break;
            case 0x01: x = k; break;
            case 0x60: a = m[k]; break;
            case 0x61: x = m[k]; break;
            case 0x02: m[k] = a; break;
            case 0x03: m[k] = x; break;
            case 0x04: case 0x0c: a += v; break;
            case 0x14: case 0x1c: a -= v; break;
            case 0x24: case 0x2c: a *= v; break;
            case 0x34: case 0x3c: if (!v) return RET_KILL_THREAD; a /= v; break;
            case 0x44: case 0x4c: a |= v; break;
            case 0x54: case 0x5c: a &= v; break;
            case 0xa4: case 0xac: a ^= v; break;
            case 0x64: case 0x6c: a <<= v & 31; break;
            case 0x74: case 0x7c: a >>= v & 31; break;
            case 0x84: a = -a; break;
            case 0x07: x = a; break;
            case 0x87: a = x; break;
            case 0x05: p += k; break;
            case 0x15: case 0x1d: p += a == v ? p->jt : p->jf; break;
            case 0x25: case 0x2d: p += a > v ? p->jt : p->jf; break;
            case 0x35: case 0x3d: p += a >= v ? p->jt : p->jf; break;
            case 0x45: case 0x4d: p += a & v ? p->jt : p->jf; break;
            case 0x06: return k;
            case 0x16: return a;
            default: return RET_KILL_PROCESS;
        }
    }
}

static void find_allowed(struct seccomp_filter *f) {
    for (unsigned nr = 0; nr < 512; nr++) {
        struct call_data d = {.nr = nr, .arch = ARCH_AARCH64};
        bool looked = false;
        if (f->parent && !(f->parent->allowed[nr / 64] >> nr % 64 & 1)) continue;
        if (run(f, &d, &looked) == RET_ALLOW && !looked) f->allowed[nr / 64] |= 1ull << nr % 64;
    }
}

bool seccomp_allows(unsigned nr) {
    if (current->seccomp_strict) return false;
    const struct seccomp_filter *f = atomic_load_explicit(&current->seccomp, memory_order_acquire);
    return !f || (nr < 512 && (f->allowed[nr / 64] >> nr % 64 & 1));
}

enum seccomp_verdict seccomp_check(struct cpu_state *cpu, unsigned nr) {
    if (seccomp_allows(nr)) return SECCOMP_GOES_ON;
    if (current->seccomp_strict) {
        if (nr == 63 || nr == 64 || nr == 93 || nr == 139) return SECCOMP_GOES_ON;             // read, write, exit, rt_sigreturn
        do_exit(SIGKILL_);
    }
    struct call_data d = {.nr = nr, .arch = ARCH_AARCH64, .pc = cpu->pc};
    memcpy(d.args, cpu->regs, sizeof d.args);
    uint32_t answer = RET_ALLOW;
    for (struct seccomp_filter *f = atomic_load(&current->seccomp); f; f = f->parent) {
        const uint32_t r = run(f, &d, NULL);
        if ((int32_t) (r & 0xffff0000u) < (int32_t) (answer & 0xffff0000u)) answer = r;
    }
    const uint32_t action = answer & 0xffff0000u, value = answer & 0xffff;
    switch (action) {
        case RET_ALLOW: return SECCOMP_GOES_ON;
        case RET_LOG: printk("%d(%s) seccomp: call %u\n", current->pid, current->comm, nr); return SECCOMP_GOES_ON;
        case RET_ERRNO: cpu->regs[0] = -(int64_t) (value > 4095 ? 4095 : value); return SECCOMP_ANSWERED;
        case RET_TRACE: cpu->regs[0] = (int64_t) _ENOSYS; return SECCOMP_ANSWERED;              // no tracer asks for these
        case RET_TRAP:
            deliver_signal(current, SIGSYS_, (struct siginfo_) {.code = 1 /* SYS_SECCOMP */, .sig_errno = value,
                .sigsys = {.addr = cpu->pc, .syscall = nr, .arch = ARCH_AARCH64}});
            return SECCOMP_ANSWERED;
        case RET_KILL_THREAD:
            printk("%d(%s) seccomp: ended by call %u\n", current->pid, current->comm, nr);
            do_exit(SIGSYS_);
        default:
            printk("%d(%s) seccomp: ended by call %u\n", current->pid, current->comm, nr);
            do_exit_group(SIGSYS_);
    }
}

static bool descends(struct seccomp_filter *f, struct seccomp_filter *from) {
    for (; f; f = f->parent) if (f == from) return true;
    return !from;
}

static int_t set_filter(dword_t flags, addr_t at) {
    if (flags & ~(TSYNC | LOG | SPEC_ALLOW | TSYNC_ESRCH)) return _EINVAL;                      // nor a listener
    struct { uint16_t n; uint8_t pad[6]; uint64_t code; } prog;
    if (user_read(at, &prog, sizeof prog)) return _EFAULT;
    if (!prog.n || prog.n > MAX_INSNS) return _EINVAL;
    if (!current->no_new_privs && !ns_capable(21)) return _EACCES;                              // CAP_SYS_ADMIN
    if (current->seccomp_strict) return _EINVAL;
    struct seccomp_filter *f = calloc(1, sizeof *f + prog.n * sizeof f->code[0]);
    if (!f) return _ENOMEM;
    if (user_read(prog.code, f->code, prog.n * sizeof f->code[0])) { free(f); return _EFAULT; }
    if (!valid(f->code, prog.n)) { free(f); return _EINVAL; }
    atomic_init(&f->refs, 1);
    f->n = prog.n;

    lock(&pids_lock);
    f->parent = atomic_load(&current->seccomp);                                                 // with this thread's reference
    f->total = f->n + 4 + (f->parent ? f->parent->total : 0);
    if (f->total > MAX_CHAIN) { unlock(&pids_lock); free(f); return _ENOMEM; }
    find_allowed(f);
    struct task *t;
    if (flags & TSYNC)
        list_for_each_entry(&current->group->threads, t, group_links)
            if (t != current && (t->seccomp_strict || !descends(f->parent, atomic_load(&t->seccomp)))) {
                const pid_t_ pid = t->pid;
                unlock(&pids_lock); free(f);
                return flags & TSYNC_ESRCH ? _ESRCH : pid;
            }
    atomic_store(&current->seccomp, f);
    if (flags & TSYNC)
        list_for_each_entry(&current->group->threads, t, group_links) if (t != current) {
            // One it is running now stays: it is in the new chain too.
            seccomp_release(atomic_exchange(&t->seccomp, seccomp_retain(f)));
            if (current->no_new_privs) t->no_new_privs = true;
        }
    unlock(&pids_lock);
    return 0;
}

int_t sys_seccomp(dword_t op, dword_t flags, addr_t args) {
    switch (op) {
        case STRICT:
            if (flags || args || atomic_load(&current->seccomp)) return _EINVAL;
            current->seccomp_strict = true;
            return 0;
        case FILTER: return set_filter(flags, args);
        case ACTION_AVAIL: {
            dword_t action;
            if (flags) return _EINVAL;
            if (user_get(args, action)) return _EFAULT;
            switch (action) {
                case RET_KILL_PROCESS: case RET_KILL_THREAD: case RET_TRAP: case RET_ERRNO: case RET_TRACE: case RET_LOG: case RET_ALLOW: return 0;
                default: return _EOPNOTSUPP;
            }
        }
        default: return _EINVAL;
    }
}

int_t seccomp_prctl(dword_t mode, addr_t args) {
    return mode == 1 ? sys_seccomp(STRICT, 0, 0) : mode == 2 ? sys_seccomp(FILTER, 0, args) : _EINVAL;
}
int seccomp_mode(struct task *t) { return t->seccomp_strict ? 1 : atomic_load(&t->seccomp) ? 2 : 0; }
