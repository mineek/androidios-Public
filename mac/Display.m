#import "Display.h"
#import <QuartzCore/QuartzCore.h>
#import "Web.h"
#include "android/graphics.h"
#include "fs/lxdisplay.h"
#include "gpu/metal.h"

static uint64_t monotonic(double timestamp) {
    return (uint64_t)(timestamp * 1e9) + clock_gettime_nsec_np(CLOCK_MONOTONIC) - clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void key(int code, bool down) {
    lx_post(&(struct lx_event){.type = LX_EV_KEY, .a = code, .b = down});
}
void androidButton(int code) { key(code, true); key(code, false); }

@interface Flipped : NSView
@end
@implementation Flipped
- (BOOL)isFlipped { return YES; }
@end

@implementation Display {
    Flipped *_pages;
    CAMetalLayer *_metal;
    CGSize _pixels;
    unsigned _dpi;
    BOOL _pressed, _keys[128], _scrolling;
    CGPoint _scroll;
    NSTimer *_endScroll;
    CGFloat _scale;                        // pixels in a point of the pages
    BOOL _desktop, _far, _holds[3];
    NSTrackingArea *_area;
    NSCursor *_none;
}
- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (instancetype)initWithSize:(NSSize)size reduced:(BOOL)reduced {
    return [self initWithSize:size pixels:reduced ? CGSizeMake(810, 1620) : CGSizeMake(1080, 2160) dpi:reduced ? 345 : 460 scale:reduced ? 2.25 : 3 desktop:NO];
}
// A point is as large as macOS has it: 160 of them are an inch to Android.
- (instancetype)initWithDesktop:(NSSize)size scale:(CGFloat)scale {
    CGSize pixels = CGSizeMake(2 * floor(size.width * scale / 2), 2 * floor(size.height * scale / 2));
    return [self initWithSize:size pixels:pixels dpi:round(160 * scale) scale:scale desktop:YES];
}
- (unsigned)desktopDPI { return _desktop ? _dpi : 0; }
- (instancetype)initWithSize:(NSSize)size pixels:(CGSize)pixels dpi:(unsigned)dpi scale:(CGFloat)scale desktop:(BOOL)desktop {
    if ((self = [super initWithFrame:(NSRect){NSZeroPoint, size}])) {
        _pixels = pixels;
        _dpi = dpi;
        _scale = scale;
        _desktop = desktop;
        _far = YES;
        self.wantsLayer = YES;
        self.layer.backgroundColor = NSColor.blackColor.CGColor;
        _pages = [[Flipped alloc] initWithFrame:self.bounds];
        [self addSubview:_pages];
        _metal = [CAMetalLayer layer];
        _metal.contentsGravity = kCAGravityResize;
        _metal.zPosition = 1;
        [self.layer addSublayer:_metal];
    }
    return self;
}
- (void)layout {
    [super layout];
    // Preserve the guest framebuffer on resize. WebKit stays in guest points.
    const CGFloat width = MIN(self.bounds.size.width, self.bounds.size.height * _pixels.width / _pixels.height), height = width * _pixels.height / _pixels.width;
    NSRect rect = NSMakeRect(NSMidX(self.bounds) - width / 2, NSMidY(self.bounds) - height / 2, width, height);
    _pages.frame = rect;
    _pages.bounds = NSMakeRect(0, 0, _pixels.width / _scale, _pixels.height / _scale);
    _far = YES;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _metal.frame = rect;
    _metal.drawableSize = _pixels;
    [CATransaction commit];
}
- (void)tick:(CADisplayLink *)link { graphics_vsync(monotonic(link.timestamp)); }
- (void)startAtRate:(unsigned)hz webList:(NSString *)list {
    screen_attach((__bridge void *)_metal);
    lx_configure(_pixels.width, _pixels.height, _dpi * 120 / 160, hz * 1000, true);
    graphics_screen(_pixels.width, _pixels.height, _dpi, hz * 1000);
    web_start(_pages, _scale, list);
    CADisplayLink *link = [self.window.screen displayLinkWithTarget:self selector:@selector(tick:)];
    link.preferredFrameRateRange = CAFrameRateRangeMake(MIN(hz, 80), hz, hz);
    [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    dprintf(666, "DISPLAY: %.0fx%.0f at %u Hz\n", _pixels.width, _pixels.height, hz);
}
- (CGPoint)pixel:(CGPoint)p {
    CGRect r = _metal.frame;
    return CGPointMake((p.x - r.origin.x) * _pixels.width / r.size.width, (p.y - r.origin.y) * _pixels.height / r.size.height);
}
- (NSView *)hitTest:(NSPoint)point {
    NSPoint p = [self convertPoint:point fromView:self.superview];
    if (!NSPointInRect(p, _metal.frame)) return nil;
    CGPoint q = [self pixel:p];
    if (!_pressed && !_scrolling && web_at(q.x, q.y)) return [super hitTest:point];
    return self;
}
- (void)touch:(enum lx_event_type)type event:(NSEvent *)event {
    CGPoint p = [self pixel:[self convertPoint:event.locationInWindow fromView:nil]];
    [self post:type at:p time:monotonic(event.timestamp)];
}
- (void)post:(enum lx_event_type)type at:(CGPoint)p time:(uint64_t)when {
    lx_post(&(struct lx_event){.type = type, .a = p.x * 64, .b = p.y * 64, .time_ns = when});
    lx_post(&(struct lx_event){.type = LX_EV_TOUCH_FRAME});
}

// ---- desktop mode: a mouse, with Android's own pointer in place of the Mac's ----
- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (!_desktop) return;
    if (_area) [self removeTrackingArea:_area];
    _area = [[NSTrackingArea alloc] initWithRect:NSZeroRect options:NSTrackingMouseEnteredAndExited | NSTrackingMouseMoved | NSTrackingCursorUpdate |
        NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect owner:self userInfo:nil];
    [self addTrackingArea:_area];
}
- (void)cursorUpdate:(NSEvent *)event {
    if (!_desktop) { [super cursorUpdate:event]; return; }
    if (!_none) _none = [[NSCursor alloc] initWithImage:[NSImage imageWithSize:NSMakeSize(16, 16) flipped:NO drawingHandler:^BOOL(NSRect r) { return YES; }] hotSpot:NSZeroPoint];
    [_none set];
}
- (void)mouseEntered:(NSEvent *)event { _far = YES; [self mouseMoved:event]; }
- (void)mouseMoved:(NSEvent *)event { if (_desktop) [self point:event]; }
- (void)point:(NSEvent *)event {
    CGPoint p = [self pixel:[self convertPoint:event.locationInWindow fromView:nil]];
    lx_post(&(struct lx_event){.type = LX_EV_POINTER, .a = p.x * 64, .b = p.y * 64, .c = _far, .time_ns = monotonic(event.timestamp)});
    _far = NO;
}
- (void)hold:(int)n down:(BOOL)down event:(NSEvent *)event {
    if (_holds[n] == down) return;
    _holds[n] = down;
    if (event) [self point:event];
    lx_post(&(struct lx_event){.type = LX_EV_BUTTON, .a = 0x110 + n, .b = down, .time_ns = event ? monotonic(event.timestamp) : clock_gettime_nsec_np(CLOCK_MONOTONIC)});
}
- (void)rightMouseUp:(NSEvent *)event { if (_desktop) [self hold:1 down:NO event:event]; }
- (void)rightMouseDragged:(NSEvent *)event { [self mouseMoved:event]; }
- (void)otherMouseDown:(NSEvent *)event { if (_desktop && event.buttonNumber == 2) [self hold:2 down:YES event:event]; }
- (void)otherMouseUp:(NSEvent *)event { if (_desktop && event.buttonNumber == 2) [self hold:2 down:NO event:event]; }
- (void)otherMouseDragged:(NSEvent *)event { [self mouseMoved:event]; }

- (void)mouseDown:(NSEvent *)event {
    [self.window makeFirstResponder:self];
    if (_desktop) { [self hold:0 down:YES event:event]; return; }
    [self finishScroll];
    _pressed = YES;
    [self touch:LX_EV_TOUCH_DOWN event:event];
}
- (void)mouseDragged:(NSEvent *)event { if (_desktop) [self point:event]; else if (_pressed) [self touch:LX_EV_TOUCH_MOVE event:event]; }
- (void)mouseUp:(NSEvent *)event {
    if (_desktop) { [self hold:0 down:NO event:event]; return; }
    if (_pressed) [self touch:LX_EV_TOUCH_UP event:event];
    _pressed = NO;
}
- (void)rightMouseDown:(NSEvent *)event { if (_desktop) [self hold:1 down:YES event:event]; else androidButton(158); }

// Turn one trackpad gesture into one drag. Android supplies the fling.
- (void)finishScroll {
    [_endScroll invalidate];
    _endScroll = nil;
    if (_scrolling) [self post:LX_EV_TOUCH_UP at:_scroll time:0];
    _scrolling = NO;
}
- (void)scrollWheel:(NSEvent *)event {
    if (_desktop) {                         // a mouse has no fling: macOS goes on after the fingers
        const CGFloat by = event.hasPreciseScrollingDeltas ? 64 : 64 * 64;
        lx_post(&(struct lx_event){.type = LX_EV_SCROLL, .a = -event.scrollingDeltaX * by, .b = event.scrollingDeltaY * by, .time_ns = monotonic(event.timestamp)});
        return;
    }
    if (_pressed || event.momentumPhase) return;
    if (event.phase & (NSEventPhaseEnded | NSEventPhaseCancelled)) { [self finishScroll]; return; }
    if (!_scrolling) {
        _scroll = [self pixel:[self convertPoint:event.locationInWindow fromView:nil]];
        [self post:LX_EV_TOUCH_DOWN at:_scroll time:monotonic(event.timestamp)];
        _scrolling = YES;
    }
    CGFloat factor = _pixels.width / _metal.frame.size.width * (event.hasPreciseScrollingDeltas ? 1 : 16);
    _scroll.x = MAX(0, MIN(_pixels.width - 1, _scroll.x + factor * event.scrollingDeltaX));
    _scroll.y = MAX(0, MIN(_pixels.height - 1, _scroll.y + factor * event.scrollingDeltaY));
    [self post:LX_EV_TOUCH_MOVE at:_scroll time:monotonic(event.timestamp)];
    [_endScroll invalidate];
    _endScroll = [NSTimer scheduledTimerWithTimeInterval:0.12 repeats:NO block:^(NSTimer *timer) { [self finishScroll]; }];
}

// macOS virtual key codes to Linux evdev, independent of typed characters.
static const unsigned char evdev[128] = {
    [0]=30,31,32,33,35,34,44,45,46,47,86,48,16,17,18,19,
    [16]=21,20,2,3,4,5,7,6,13,10,8,12,9,11,27,24,
    [32]=22,26,23,25,28,38,36,40,37,39,43,51,53,49,50,52,
    [48]=15,57,41,14, [53]=158, [56]=42,58,56,29,54,100,97,
    [65]=83, [67]=55, [69]=78, [71]=69, [75]=98, [76]=96, [78]=74,
    [82]=82,79,80,81,75,76,77,71, [91]=72,73,
    [96]=63,64,65,61,66,67, [103]=87, [109]=68, [111]=88,
    [115]=102,104,111,62,107,60,109,59,105,106,108,103,
};
- (void)setKey:(unsigned)k down:(BOOL)down {
    if (k >= 128 || !evdev[k] || _keys[k] == down) return;
    _keys[k] = down;
    key(evdev[k], down);
}
- (void)keyDown:(NSEvent *)event { [self setKey:event.keyCode down:YES]; }
- (void)keyUp:(NSEvent *)event { [self setKey:event.keyCode down:NO]; }
- (void)flagsChanged:(NSEvent *)event {
    unsigned k = event.keyCode;
    static const NSEventModifierFlags masks[] = {NSEventModifierFlagShift, NSEventModifierFlagCapsLock,
        NSEventModifierFlagOption, NSEventModifierFlagControl, NSEventModifierFlagShift, NSEventModifierFlagOption, NSEventModifierFlagControl};
    if (k >= 56 && k <= 62) [self setKey:k down:(event.modifierFlags & masks[k - 56]) != 0 && !_keys[k]];
}
- (void)releaseInput {
    [self finishScroll];
    for (int n = 0; n < 3; n++) [self hold:n down:NO event:nil];
    for (unsigned k = 0; k < 128; k++) [self setKey:k down:NO];
    if (_pressed) {
        lx_post(&(struct lx_event){.type = LX_EV_TOUCH_CANCEL});
        lx_post(&(struct lx_event){.type = LX_EV_TOUCH_FRAME});
        _pressed = NO;
    }
}
@end
