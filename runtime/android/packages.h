// APKs that the user gave to the app, for Android: /dev/ios-packages.
#ifndef ANDROID_PACKAGES_H
#define ANDROID_PACKAGES_H
#include <stdbool.h>
#define PACKAGES_MINOR 241                 // of MISC_MAJOR
extern struct dev_ops packages_dev;

// Installs what can be read from fd, which is closed afterwards. done is called once on
// some thread: with the app's name, or with what is wrong. That can take until Android has started.
void packages_install(int fd, const char *name, void (*done)(void *arg, bool ok, const char *text), void *arg);
#endif
