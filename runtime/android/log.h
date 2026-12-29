// Android's log. There is no logd: what programs write to its socket goes to
// the runtime's own log, so it works from the first process on.
#ifndef ANDROID_LOG_H
#define ANDROID_LOG_H
#include "fs/fd.h"
#define ANDROID_LOG_SOCKET "/dev/socket/logdw"
void android_log_attach(struct fd *sock);      // it was connected to that path
#endif
