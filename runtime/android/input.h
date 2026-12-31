// Linux input devices, /dev/input/event*: the screen's touches, the device's buttons and a keyboard. In
// desktop mode also a mouse, and a touchpad.
#ifndef ANDROID_INPUT_H
#define ANDROID_INPUT_H
#include "fs/dev.h"
#include "fs/lx_abi.h"

#define INPUT_MAJOR 13                     // minor 64 is event0
#define INPUT_PHONE_DEVICES 3               // what is there without desktop mode
#define INPUT_DEVICES 5
extern struct dev_ops input_dev;

void input_screen(unsigned width, unsigned height);     // what positions are relative to
void input_desktop(unsigned dpi);          // before Android starts
void input_post(const struct lx_event *event);
#endif
