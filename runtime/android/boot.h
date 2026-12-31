#ifndef ANDROID_BOOT_H
#define ANDROID_BOOT_H
#include <stdbool.h>

#define MAC_ADB_PORT "15555"
int android_mac_adb(void);

// What Linux and Android's first stage init provide before /system/bin/init
// second_stage starts: device nodes and the kernel's file systems.
// desktop_dpi: how dense the screen is in desktop mode, with windows and a mouse. 0 is a phone.
int android_prepare(bool reduced_resolution, unsigned refresh_hz, unsigned desktop_dpi);
#endif
