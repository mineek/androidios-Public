// Web pages, which iOS shows for Android: /dev/ios-web. image/webview is the other side in
// Android and app/Web.m that of the app; what they tell each other is JSON.
#ifndef ANDROID_WEB_H
#define ANDROID_WEB_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "fs/dev.h"

#define WEB_MINOR 242                      // of MISC_MAJOR
extern struct dev_ops web_dev;

// A process that has the device open is a session. It reads and writes messages, each after its size
// in 4 bytes, the lowest first. The first that it gets is {"session": number, "secret": number}.
struct web_host {
    void (*message)(uint32_t session, uint32_t uid, const void *text, size_t size);
    void (*gone)(uint32_t session);
};
void web_host(const struct web_host *host);         // without one there are no pages
void web_send(uint32_t session, const void *text, size_t size);

// Where a page is, Android draws a buffer of 16x16 pixels that are white to the eye. In the lowest bits of
// their colors is what page it is. The app shows the page behind that place, where the picture is transparent.
#define WEB_MARK 16
#define WEB_MAGIC 0x616e64726f776562ull
struct web_place { uint32_t session, view; float frame[4]; };   // left, top, right, bottom; pixels of the screen
bool web_marked(const uint32_t *pixels, size_t stride, struct web_place *place);
// Called with every picture that has pages, and once when there are none anymore. On any thread.
extern void (*web_shown)(const struct web_place *places, unsigned count);
#endif
