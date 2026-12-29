#ifndef ANDROID_BOOT_H
#define ANDROID_BOOT_H
#include <stdbool.h>
// What Linux and Android's first stage init provide before /system/bin/init
// second_stage starts: device nodes and the kernel's file systems.
int android_prepare(bool reduced_resolution);
#endif
