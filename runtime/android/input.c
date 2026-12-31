#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "kernel/calls.h"
#include "fs/poll.h"
#include "android/input.h"

enum { EV_SYN, EV_KEY, EV_REL, EV_ABS };
#define SYN_DROPPED 3
#define BTN_TOUCH 0x14a
#define KEY_Q 16
#define ABS_MT_SLOT 0x2f
#define ABS_MT_POSITION_X 0x35
#define ABS_MT_POSITION_Y 0x36
#define ABS_MT_TRACKING_ID 0x39
#define PROP_POINTER 0
#define PROP_DIRECT 1
#define REL_X 0
#define REL_Y 1
#define REL_HWHEEL 6
#define REL_WHEEL 8
#define REL_WHEEL_HI_RES 0x0b
#define REL_HWHEEL_HI_RES 0x0c
#define BTN_LEFT 0x110
#define BTN_TOOL_FINGER 0x145
#define SLOTS 10
#define RANGE 65535                        // positions, whatever the size of the screen

struct input_event { uint64_t sec, usec; uint16_t type, code; int32_t value; };
struct input_absinfo { int32_t value, minimum, maximum, fuzz, flat, resolution; };

static const uint16_t buttons[] = {102 /* home */, 113 /* mute */, 114, 115 /* volume */, 116 /* power */, 139 /* menu */, 142 /* sleep */,
    143 /* wake */, 158 /* back */, 163, 164, 165, 166 /* media: next, play, previous, stop */, 172 /* home page */, 217 /* search */, 580 /* recent apps */, 0};
static uint16_t keyboard[128];              // all keys that a keyboard has, from 1 on
static const uint16_t touch_keys[] = {BTN_TOUCH, 0}, mouse_keys[] = {BTN_LEFT, 0x111 /* right */, 0x112 /* middle */, 0x113 /* back */, 0x114 /* forward */, 0};
static const uint16_t pad_keys[] = {BTN_LEFT, BTN_TOOL_FINGER, BTN_TOUCH, 0};
// Android only starts with windows if it finds a touchpad and a keyboard. The touchpad is silent: macOS has
// made its gestures into movements and scrolling already, which come from the mouse.
enum { TOUCHSCREEN, BUTTONS, KEYBOARD, MOUSE, TOUCHPAD };
static const struct { const char *name, *where; const uint16_t *keys; uint16_t product; } devices[INPUT_DEVICES] = {
    {"iOS touchscreen", "ios/touch", touch_keys, 1}, {"iOS buttons", "ios/buttons", buttons, 2}, {"iOS keyboard", "ios/keyboard", keyboard, 3},
    {"iOS mouse", "ios/mouse", mouse_keys, 4}, {"iOS touchpad", "ios/touchpad", pad_keys, 5},
};
static unsigned desktop;                    // how dense the screen is in desktop mode, or 0

#define QUEUE 1024
struct client {
    struct list link;
    struct fd *fd;
    unsigned device, head;
    _Atomic unsigned count;
    int clock;
    struct input_event events[QUEUE];
};
static lock_t lock_ = LOCK_INITIALIZER;
static struct list clients = LIST_INITIALIZER(clients);
static unsigned screen_width = 1280, screen_height = 800;
static struct { bool down; int id, x, y, tracking; } slots[SLOTS];
static int slot_now, next_tracking;
static uint8_t keys_down[INPUT_DEVICES][96];
static struct { double x, y; int rest_x, rest_y, notch_x, notch_y; } mouse;    // where Android has the pointer; what is left to scroll

void input_desktop(unsigned dpi) { desktop = dpi; }

void input_screen(unsigned width, unsigned height) {
    lock(&lock_);
    if (width && height) { screen_width = width; screen_height = height; }
    unlock(&lock_);
}

// ---- events, with lock_ held -------------------------------------------------
// A packet is everything up to a SYN_REPORT; readers are only woken for whole ones.
static struct { uint16_t type, code; int32_t value; } packet[SLOTS * 5 + 4];
static unsigned packet_size;

static void add(uint16_t type, uint16_t code, int32_t value) {
    if (packet_size < sizeof packet / sizeof *packet) packet[packet_size++] = (typeof(*packet)) {type, code, value};
}

static void put(struct client *c, uint64_t ns, uint16_t type, uint16_t code, int32_t value) {
    c->events[(c->head + c->count++) % QUEUE] = (struct input_event) {ns / 1000000000, ns % 1000000000 / 1000, type, code, value};
}

static void send_packet(unsigned device, uint64_t time_ns) {
    if (!packet_size) return;
    struct timespec real, mono;
    clock_gettime(CLOCK_REALTIME, &real); clock_gettime(CLOCK_MONOTONIC, &mono);
    const int64_t ahead = (int64_t) (real.tv_sec - mono.tv_sec) * 1000000000 + real.tv_nsec - mono.tv_nsec;
    struct client *c;
    list_for_each_entry(&clients, c, link) {
        if (c->device != device) continue;
        const uint64_t ns = c->clock ? time_ns : time_ns + ahead;
        if (c->count + packet_size + 1 > QUEUE) {       // it asks for the state then
            c->head = c->count = 0;
            put(c, ns, EV_SYN, SYN_DROPPED, 0);
        } else for (unsigned i = 0; i < packet_size; i++) put(c, ns, packet[i].type, packet[i].code, packet[i].value);
        put(c, ns, EV_SYN, 0, 0);
        poll_wakeup(c->fd, POLL_READ);
    }
    packet_size = 0;
}

static bool any_down(void) { for (int i = 0; i < SLOTS; i++) if (slots[i].down) return true; return false; }

static int scaled(int64_t at, unsigned size) {          // `at` in 1/64 pixel
    const int64_t v = at * RANGE / ((int64_t) size * 64);
    return v < 0 ? 0 : v > RANGE ? RANGE : (int) v;
}

static void touch(const struct lx_event *e) {
    int s = -1;
    for (int i = 0; i < SLOTS; i++) if (slots[i].down && slots[i].id == e->id) s = i;
    const bool lift = e->type == LX_EV_TOUCH_UP || e->type == LX_EV_TOUCH_CANCEL, before = any_down();
    if (s < 0) {
        if (e->type != LX_EV_TOUCH_DOWN) return;
        for (int i = SLOTS - 1; i >= 0; i--) if (!slots[i].down) s = i;
        if (s < 0) return;
    }
    if (s != slot_now) add(EV_ABS, ABS_MT_SLOT, slot_now = s);
    if (lift) {
        slots[s].down = false;
        add(EV_ABS, ABS_MT_TRACKING_ID, slots[s].tracking = -1);
    } else {
        const bool new = !slots[s].down;
        if (new) {
            slots[s].down = true; slots[s].id = e->id;
            next_tracking = (next_tracking + 1) & 0xffff;
            add(EV_ABS, ABS_MT_TRACKING_ID, slots[s].tracking = next_tracking);
        }
        const int x = scaled(e->a, screen_width), y = scaled(e->b, screen_height);
        if (new || x != slots[s].x) add(EV_ABS, ABS_MT_POSITION_X, slots[s].x = x);
        if (new || y != slots[s].y) add(EV_ABS, ABS_MT_POSITION_Y, slots[s].y = y);
    }
    if (before != any_down()) add(EV_KEY, BTN_TOUCH, !before);
}

__attribute__((constructor)) static void name_keys(void) { for (unsigned i = 0; i < 127; i++) keyboard[i] = i + 1; }
static bool has_key(unsigned device, unsigned code) {
    for (const uint16_t *k = devices[device].keys; *k; k++) if (*k == code) return true;
    return false;
}

// Android moves the pointer by what a mouse moved, and keeps it on the screen. At its lowest speed and
// without acceleration (android/boot.c) that is one pixel on a screen of 320 dpi, two on one of 640.
static int move(double *at, int64_t to, unsigned size) {
    const double most = size - 1, pixels = desktop / 320.0;
    const double want = to < 0 ? 0 : to / 64.0 > most ? most : to / 64.0;
    const int by = (int) lround((want - *at) / pixels);
    *at = fmin(most, fmax(0, *at + by * pixels));
    return by;
}
static void point(const struct lx_event *e) {
    if (e->c) {                             // it came from elsewhere: go by a corner, the place of which is known
        add(EV_REL, REL_X, -65536); add(EV_REL, REL_Y, -65536);
        send_packet(MOUSE, e->time_ns);
        mouse.x = mouse.y = 0;
    }
    const int x = move(&mouse.x, e->a, screen_width), y = move(&mouse.y, e->b, screen_height);
    if (x) add(EV_REL, REL_X, x);
    if (y) add(EV_REL, REL_Y, y);
    send_packet(MOUSE, e->time_ns);
}
// 120 is one step of a wheel, for which Android scrolls 64 of its points.
static void wheel(int by, int *rest, int *notch, uint16_t fine, uint16_t coarse) {
    *rest += by * 120;
    const int now = *rest / (64 * 64);
    if (!now) return;
    *rest -= now * 64 * 64;
    add(EV_REL, fine, now);
    *notch += now;
    if (*notch / 120) { add(EV_REL, coarse, *notch / 120); *notch %= 120; }
}

void input_post(const struct lx_event *e) {
    static uint64_t touched;                            // when the events of this group happened
    lock(&lock_);
    switch (e->type) {
        case LX_EV_TOUCH_DOWN: case LX_EV_TOUCH_MOVE: case LX_EV_TOUCH_UP: case LX_EV_TOUCH_CANCEL:
            // Two changes to a finger do not fit in one packet, nor do more than there is room for.
            if (packet_size + 6 > sizeof packet / sizeof *packet || (packet_size && e->type != LX_EV_TOUCH_MOVE)) send_packet(0, touched);
            touched = e->time_ns;
            touch(e);
            break;
        case LX_EV_TOUCH_FRAME:
            send_packet(0, touched);
            break;
        case LX_EV_POINTER: case LX_EV_BUTTON: case LX_EV_SCROLL:
            if (!desktop) break;
            send_packet(0, touched);
            if (e->type == LX_EV_POINTER) { point(e); break; }
            if (e->type == LX_EV_SCROLL) {
                wheel(e->a, &mouse.rest_x, &mouse.notch_x, REL_HWHEEL_HI_RES, REL_HWHEEL);
                wheel(e->b, &mouse.rest_y, &mouse.notch_y, REL_WHEEL_HI_RES, REL_WHEEL);
            } else if (has_key(MOUSE, e->a)) {
                if (e->b) keys_down[MOUSE][e->a / 8] |= 1 << e->a % 8; else keys_down[MOUSE][e->a / 8] &= ~(1 << e->a % 8);
                add(EV_KEY, e->a, e->b);
            }
            send_packet(MOUSE, e->time_ns);
            break;
        case LX_EV_KEY:
        {
            const unsigned d = has_key(1, e->a) ? 1 : 2;
            if (!has_key(d, e->a)) break;
            send_packet(0, touched);
            if (e->b) keys_down[d][e->a / 8] |= 1 << e->a % 8; else keys_down[d][e->a / 8] &= ~(1 << e->a % 8);
            add(EV_KEY, e->a, e->b);
            send_packet(d, e->time_ns);
            break;
        }
    }
    unlock(&lock_);
}

// ---- the device ----------------------------------------------------------------

static int input_open(int UNUSED(major), int minor, struct fd *fd) {
    if (minor < 64 || minor >= 64 + INPUT_DEVICES) return _ENXIO;
    struct client *c = calloc(1, sizeof *c);
    if (!c) return _ENOMEM;
    c->device = minor - 64;
    c->fd = fd;
    fd->data = c;
    lock(&lock_);
    list_add(&clients, &c->link);
    unlock(&lock_);
    return 0;
}

static int input_close(struct fd *fd) {
    struct client *c = fd->data;
    lock(&lock_);
    list_remove(&c->link);
    unlock(&lock_);
    free(c);
    return 0;
}

static ssize_t input_read(struct fd *fd, void *buf, size_t size) {
    struct client *c = fd->data;
    if (size < sizeof(struct input_event)) return _EINVAL;
    size_t done = 0;
    lock(&lock_);
    for (; c->count && done + sizeof(struct input_event) <= size; done += sizeof(struct input_event)) {
        memcpy((char *) buf + done, &c->events[c->head], sizeof(struct input_event));
        c->head = (c->head + 1) % QUEUE; c->count--;
    }
    unlock(&lock_);
    return done ? (ssize_t) done : _EAGAIN;
}
static ssize_t input_write(struct fd *UNUSED(fd), const void *UNUSED(buf), size_t size) { return size; }     // lights of a keyboard

static int input_poll(struct fd *fd) {
    struct client *c = fd->data;
    return c->count ? POLL_READ : 0;        // without the lock, which send_packet() has when it wakes who polls
}

static ssize_t input_ioctl_size(int cmd) {
    if (((uint32_t) cmd >> 8 & 0xff) != 'E') return -1;
    const unsigned nr = cmd & 0xff;
    return nr == 0x90 || nr == 0x91 || nr == 0x81 ? 0 : (uint32_t) cmd >> 16 & 0x3fff;     // GRAB, REVOKE, RMFF have a number
}

static int text(void *arg, size_t size, const char *s) {
    size_t n = strlen(s) + 1;
    if (n > size) n = size;
    memcpy(arg, s, n);
    return n;
}
static void set(uint8_t *bits, size_t size, unsigned n) { if (n / 8 < size) bits[n / 8] |= 1 << n % 8; }

static int input_ioctl(struct fd *fd, int cmd, void *arg) {
    struct client *c = fd->data;
    const unsigned nr = cmd & 0xff, d = c->device;
    const size_t size = (uint32_t) cmd >> 16 & 0x3fff;
    const bool touch = d == TOUCHSCREEN, positions = touch || d == TOUCHPAD;
    switch (nr) {
        case 0x01: if (size < 4) return _EINVAL; *(int *) arg = 0x010001; return 0;        // EVIOCGVERSION
        case 0x02: {                       // EVIOCGID: bus (host), vendor, product, version
            const uint16_t id[4] = {0x19, 0x05ac, devices[d].product, 1};
            if (size < sizeof id) return _EINVAL;
            memcpy(arg, id, sizeof id);
            return 0;
        }
        case 0x06: return text(arg, size, devices[d].name);
        case 0x07: return text(arg, size, devices[d].where);
        case 0x08: return _ENOENT;         // no unique name
        case 0x09:                         // EVIOCGPROP
            memset(arg, 0, size);
            if (touch) set(arg, size, PROP_DIRECT);
            if (d == TOUCHPAD || d == MOUSE) set(arg, size, PROP_POINTER);
            return size;
        case 0x0a: {                       // EVIOCGMTSLOTS: a code, then its value for every slot
            if (!positions || size < 4) return _EINVAL;
            int32_t *v = arg;
            if (!touch) { for (unsigned i = 1; (i + 1) * 4 <= size; i++) v[i] = v[0] == ABS_MT_TRACKING_ID ? -1 : 0; return 0; }
            lock(&lock_);
            for (unsigned i = 0; i < SLOTS && (i + 2) * 4 <= size; i++)
                v[i + 1] = v[0] == ABS_MT_TRACKING_ID ? (slots[i].down ? slots[i].tracking : -1) : v[0] == ABS_MT_POSITION_X ? slots[i].x : slots[i].y;
            unlock(&lock_);
            return 0;
        }
        case 0x18:                         // EVIOCGKEY
            memset(arg, 0, size);
            lock(&lock_);
            if (touch) { if (any_down()) set(arg, size, BTN_TOUCH); }
            else memcpy(arg, keys_down[d], size < sizeof keys_down[d] ? size : sizeof keys_down[d]);
            unlock(&lock_);
            return size;
        case 0x19: case 0x1a: case 0x1b: memset(arg, 0, size); return size;                // lights, sounds, switches
        case 0xa0: {                       // EVIOCSCLOCKID
            const int clock = *(int *) arg;
            if (clock != 0 && clock != 1 && clock != 7) return _EINVAL;
            c->clock = clock;
            return 0;
        }
        case 0x90: case 0x91: return 0;
    }
    if (nr >= 0x20 && nr < 0x40) {         // EVIOCGBIT: which types of events, and which of a type
        memset(arg, 0, size);
        if (nr == 0x20) { set(arg, size, EV_SYN); set(arg, size, EV_KEY); if (positions) set(arg, size, EV_ABS); if (d == MOUSE) set(arg, size, EV_REL); }
        // With a Q, Android takes it for a full keyboard, and has no use for its own on the screen. It is
        // always there, whether the iPhone has one or not; what is typed on one arrives all the same. A Mac has one.
        else if (nr == 0x20 + EV_KEY) { for (const uint16_t *k = devices[d].keys; *k; k++) if (*k != KEY_Q || desktop) set(arg, size, *k); }
        else if (nr == 0x20 + EV_REL && d == MOUSE) {
            set(arg, size, REL_X); set(arg, size, REL_Y); set(arg, size, REL_WHEEL); set(arg, size, REL_HWHEEL);
            set(arg, size, REL_WHEEL_HI_RES); set(arg, size, REL_HWHEEL_HI_RES);
        }
        else if (nr == 0x20 + EV_ABS && positions) {
            set(arg, size, ABS_MT_SLOT); set(arg, size, ABS_MT_POSITION_X); set(arg, size, ABS_MT_POSITION_Y); set(arg, size, ABS_MT_TRACKING_ID);
        }
        return size;
    }
    if (nr >= 0x40 && nr < 0x80 && positions && size >= sizeof(struct input_absinfo)) {        // EVIOCGABS
        struct input_absinfo *a = arg;
        *a = (struct input_absinfo) {0};
        switch (nr - 0x40) {
            case ABS_MT_SLOT: a->value = touch ? slot_now : 0; a->maximum = SLOTS - 1; break;
            case ABS_MT_TRACKING_ID: a->maximum = 0xffff; break;
            case ABS_MT_POSITION_X: case ABS_MT_POSITION_Y: a->maximum = touch ? RANGE : 4000; a->resolution = touch ? 0 : 32; break;
        }
        return 0;
    }
    return _EINVAL;
}

struct dev_ops input_dev = {
    .open = input_open,
    .fd = {.ioctl_size = input_ioctl_size, .ioctl = input_ioctl, .read = input_read, .write = input_write, .poll = input_poll, .close = input_close},
};
