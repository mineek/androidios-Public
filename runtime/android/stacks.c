// Where the guest's threads are, for debugging: file names and offsets of their
// frames. tools/symbols.py turns these into functions.
#include <stdlib.h>
#include <string.h>
#include "kernel/calls.h"
#include "kernel/task.h"
#include "fs/proc.h"
#include "android/stacks.h"
extern void proc_maps_dump(struct task *task, struct proc_data *buf);

static void where(FILE *out, const char *maps, uint64_t pc) {
    for (const char *l = maps; l && *l; ) {
        unsigned long long from, to, offset;
        char path[1024] = "";
        if (sscanf(l, "%llx-%llx %*s %llx %*s %*d %1023[^\n]", &from, &to, &offset, path) >= 3 && pc >= from && pc < to) {
            fprintf(out, "    %s+%#llx\n", path[0] ? path : "?", pc - from + offset);
            return;
        }
        l = strchr(l, '\n'); if (l) l++;
    }
    fprintf(out, "    %#llx\n", (unsigned long long) pc);
}

void stacks_print(FILE *out, int process) {
    for (int pid = 1; pid < 32768; pid++) {
        lock(&pids_lock);
        struct task *t = pid_get_task(pid);
        if (t && (!process || t->tgid == process) && t->mem) {
            struct proc_data maps = {0};
            lock(&t->general_lock);
            proc_maps_dump(t, &maps);
            unlock(&t->general_lock);
            proc_buf_append(&maps, "", 1);
            fprintf(out, "STACK %d %d %.16s\n", t->tgid, t->pid, t->comm);
            uint64_t fp = t->cpu.regs[29], frame[2];
            where(out, maps.data, t->cpu.pc); where(out, maps.data, t->cpu.regs[30] - 4);
            for (int i = 0; i < 40 && fp && !user_read_task(t, fp, frame, sizeof frame) && frame[0] > fp; i++) {
                where(out, maps.data, (frame[1] & 0x7fffffffff) - 4);
                fp = frame[0];
            }
            free(maps.data);
        }
        unlock(&pids_lock);
    }
    fflush(out);
}

// What every process has mapped. They share one address space, so this is where it went.
void maps_print(FILE *out) {
    for (int pid = 1; pid < 32768; pid++) {
        lock(&pids_lock);
        struct task *t = pid_get_task(pid);
        if (t && t->tgid == pid && t->mem) {
            struct proc_data maps = {0};
            lock(&t->general_lock);
            proc_maps_dump(t, &maps);
            unlock(&t->general_lock);
            proc_buf_append(&maps, "", 1);
            fprintf(out, "MAPS %d %.16s\n%s", t->tgid, t->comm, maps.data);
            free(maps.data);
        }
        unlock(&pids_lock);
    }
    fprintf(out, "MAPS END\n");
    fflush(out);
}
