#ifndef KERNEL_REST_H
#define KERNEL_REST_H
#include <stdbool.h>
struct task;
struct futex_wait;
// The end of a rest, in futex.c: 0 if it was woken, or _EINTR. And in binder.c.
int futex_rest_end(struct futex_wait *wait);
void binder_rest_end(void *thread, bool leaves);
enum { REST_NONE, REST_ASLEEP, REST_WANTED };   // the last: to be started, once iOS has a thread
bool task_may_rest(void);
// How long a wait lasts before it asks that; 0 if there is no need to ever.
unsigned task_rest_ms(void);
void task_rest(void);
// Before others can find what the current thread is about to rest for.
void task_rest_prepare(void);
// There is something for that thread, which rests or is about to. For under any lock.
void task_rest_call(int pid);
void task_rested(void);
// Whether it had no host thread, and thus need not be interrupted.
bool task_wake_rested(struct task *task);
#endif
