#ifndef ANDROID_BINDER_H
#define ANDROID_BINDER_H
#include "fs/dev.h"
#define BINDER_MAJOR 250                   // minors 0 binder, 1 hwbinder, 2 vndbinder
extern struct dev_ops binder_dev;
#endif
