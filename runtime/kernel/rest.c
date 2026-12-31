// Android keeps hundreds of threads that wait for a message that rarely comes: the
// system server of One UI alone has 400, while iOS allows an app about 1000. A thread
// that has waited in epoll for a while, and has seconds to go, gives its host thread back.
// All that it is lies in struct task. One watcher waits for all of their epolls, and
// starts a host thread that makes the same system call again. So do signals. Threads that
// wait for a futex or for binder stay in its queue, and whoever takes them out calls here.
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>
#include "kernel/calls.h"
#include "kernel/task.h"
#include "kernel/rest.h"
#include "fs/fd.h"
#include "fs/poll.h"
#include "native/native.h"
#include "platform/guest_memory.h"

#ifdef __APPLE__
#include <sys/event.h>
static int queue = -1;
static _Atomic unsigned failed;
static unsigned above = 300;               // with fewer threads there is no need


static void start_again(struct task *task) {
    if (task_resume_thread(task)) return;
    atomic_store(&task->rest, REST_WANTED);
    atomic_store(&failed, 1);
}
// The caller keeps the task: pids_lock, or its sighand's lock.
bool task_wake_rested(struct task *task) {
    int was = REST_ASLEEP;
    if (!atomic_compare_exchange_strong(&task->rest, &was, REST_NONE)) return was == REST_WANTED;
    start_again(task);
    return true;
}
static void *watch(void *unused) {
    (void) unused;
    pthread_setname_np("resting threads");
    for (;;) {
        struct kevent events[64];
        const struct timespec soon = {.tv_nsec = 10000000};
        const int n = kevent(queue, NULL, 0, events, 64, atomic_load(&failed) ? &soon : NULL);
        lock(&pids_lock);
        for (int i = 0; i < n; i++) {
            struct task *task = pid_get_task((pid_t_) (intptr_t) events[i].udata);
            if (!task) continue;
            if (events[i].filter == EVFILT_USER) atomic_store(&task->rest_called, true);
            task_wake_rested(task);
        }
        // iOS had no thread to give.
        if (atomic_exchange(&failed, 0))
            for (unsigned pid = next_task_pid_locked(1); pid; pid = next_task_pid_locked(pid + 1)) {
                struct task *task = pid_get_task(pid);
                int was = REST_WANTED;
                if (task && atomic_compare_exchange_strong(&task->rest, &was, REST_NONE)) start_again(task);
            }
        unlock(&pids_lock);
    }
    return NULL;
}
static void init(void) {
    const char *s = getenv("LX_REST");     // for tests: from how many threads on
    if (s) above = atoi(s);
    else if (task_thread_limit > IOS_GUEST_THREADS) return;
    const int q = kqueue();
    pthread_t thread;
    if (q < 0) return;
    queue = q;
    if (pthread_create(&thread, NULL, watch, NULL)) { queue = -1; close(q); }
    else pthread_detach(thread);
}
// Real-time threads stay. The new host thread takes over any other priority.
bool task_may_rest(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, init);
    return queue >= 0 && task_thread_count() > above && !current->has_saved_mask && !current->ptrace.traced &&
        !current->ptrace.syscall_trace && current->sched_policy != 1 && current->sched_policy != 2 && current->mem &&
        !current->rest_fd && !current->rest_futex;
}
unsigned task_rest_ms(void) {
    if (task_may_rest()) return task_thread_count() > IOS_GUEST_THREADS * 3 / 4 ? 1000 : 4000;
    return queue >= 0 ? 10000 : 0;
}
void task_rest_prepare(void) { atomic_store(&current->rest_called, false); }
void task_rest_call(int pid) {
    struct kevent event;
    EV_SET(&event, pid, EVFILT_USER, EV_ADD | EV_ONESHOT, NOTE_TRIGGER, 0, (void *) (intptr_t) pid);
    while (kevent(queue, &event, 1, NULL, 0, NULL) < 0) usleep(100);     // or it would sleep forever
}

// Between two instructions of the guest, after the wait said it should rest.
void task_rest(void) {
    struct task *self = current;
    struct fd *epoll = self->rest_binder ? NULL : self->rest_fd;
    struct cpu_state *cpu = &self->cpu;
    struct native_calls *calls;
    // A signal's handler goes first: the wait has ended for it.
    if (cpu->pc != self->syscall_restart_pc || self->group->doing_group_exit || !native_calls_take(&calls)) goto stay;
    lock(&pids_lock);
    lock(&self->sighand->lock);
    struct kevent event;
    if (epoll) EV_SET(&event, epoll->real_fd, EVFILT_READ, EV_ADD | EV_ONESHOT, 0, 0, (void *) (intptr_t) self->pid);
    if ((self->pending & ~self->blocked) || self->group->doing_group_exit || self->exiting || (!epoll && atomic_load(&self->rest_called)) ||
            (epoll && kevent(queue, &event, 1, NULL, 0, NULL) < 0)) {
        unlock(&self->sighand->lock);
        unlock(&pids_lock);
        native_calls_adopt(calls, cpu);
        goto stay;
    }
    if (self->rest_until) {
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
        const uint64_t at = now.tv_sec * 1000000000ull + now.tv_nsec;
        const uint64_t left = self->rest_until > at ? self->rest_until - at : 1, day = 86400000000000ull;
        EV_SET(&event, self->pid, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_NSECONDS, left < day ? left : day, (void *) (intptr_t) self->pid);
        if (kevent(queue, &event, 1, NULL, 0, NULL) < 0) {
            unlock(&self->sighand->lock);
            unlock(&pids_lock);
            native_calls_adopt(calls, cpu);
            goto stay;
        }
    }
    self->rest_pc = cpu->pc;
    cpu->pc -= 4;
    cpu->regs[0] = self->syscall_restart_arg0;
    self->native_calls = calls;
    current = NULL;                        // from here on it is another thread's
    atomic_store(&self->rest, REST_ASLEEP);
    unlock(&self->sighand->lock);
    unlock(&pids_lock);
    pthread_exit(NULL);
stay:
    if (cpu->pc == self->syscall_restart_pc) { self->rest_pc = cpu->pc; cpu->pc -= 4; cpu->regs[0] = self->syscall_restart_arg0; }
    task_rested();
}
// On the new host thread, or on the old one if it stayed.
void task_rested(void) {
    struct fd *fd = current->rest_fd;
    struct futex_wait *futex = current->rest_futex;
    if (!fd && !futex) return;
    struct kevent event;
    if (fd && !current->rest_binder) {
        EV_SET(&event, fd->real_fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
        kevent(queue, &event, 1, NULL, 0, NULL);
    }
    if (current->rest_until) {
        EV_SET(&event, current->pid, EVFILT_TIMER, EV_DELETE, 0, 0, NULL);
        kevent(queue, &event, 1, NULL, 0, NULL);
    }
    // The wait ends for a signal. If it were made again, its handler would run
    // before that, and the thread would sleep on without having heard of it.
    const bool again = current->cpu.pc + 4 == current->syscall_restart_pc, ends = task_interrupted(current);
    int res = _EINTR;
    if (current->rest_binder) binder_rest_end(current->rest_binder, ends || !again);
    current->rest_binder = NULL;
    current->rest_fd = NULL;
    if (fd) fd_close(fd);
    // Otherwise sys_futex goes on with it, still in the queue.
    if (futex && (ends || !again)) {
        current->rest_futex = NULL;
        res = futex_rest_end(futex);
    }
    if (ends && again) {
        current->cpu.pc += 4;
        current->rest_pc = 0;
        current->cpu.regs[0] = (int64_t) res;
        current->syscall_restartable = res == _EINTR && current->syscall_restart_num != 29;     // not ioctl
    }
}
#else
bool task_wake_rested(struct task *task) { (void) task; return false; }
bool task_may_rest(void) { return false; }
void task_rest(void) {}
void task_rested(void) {}
unsigned task_rest_ms(void) { return 0; }
void task_rest_prepare(void) {}
void task_rest_call(int pid) { (void) pid; }
#endif
