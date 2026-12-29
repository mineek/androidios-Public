#ifndef ANDROID_NETWORK_APPLE_H
#define ANDROID_NETWORK_APPLE_H
#define NETWORK_TEXT 4096
void network_start(void);                  // calls network_changed() now and whenever something is different
void network_changed(const char *text);
#endif
