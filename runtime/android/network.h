// The network that iOS has, for Android: /dev/ios-network.
#ifndef ANDROID_NETWORK_H
#define ANDROID_NETWORK_H
#include "fs/dev.h"
#include "android/network_apple.h"
#define NETWORK_MINOR 240                  // of MISC_MAJOR
extern struct dev_ops network_dev;
#endif
