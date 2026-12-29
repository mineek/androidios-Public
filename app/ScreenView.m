#import <QuartzCore/CAMetalLayer.h>
#include <time.h>
#import "Keys.h"
#import "ScreenView.h"
#import "Web.h"
#include "fs/lxdisplay.h"
#include "gpu/metal.h"

// UIKit counts the time that the device was awake, Android's clock (the
// kernel's CLOCK_MONOTONIC) all of it.
uint64_t monotonic(NSTimeInterval uptime) {
    const int64_t ahead = clock_gettime_nsec_np(CLOCK_MONOTONIC) - clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    return (int64_t) (uptime * 1e9) + ahead;
}

@implementation ScreenView {
    UITouch *_fingers[10];                 // a finger keeps its number until it is lifted
}

+ (Class)layerClass { return CAMetalLayer.class; }

- (instancetype)initWithFrame:(CGRect)frame {
    if ((self = [super initWithFrame:frame])) {
        self.multipleTouchEnabled = YES;
        self.contentScaleFactor = UIScreen.mainScreen.nativeScale;
        self.backgroundColor = UIColor.clearColor;             // web pages are behind this
        self.tag = 1;
        self.layer.contentsGravity = kCAGravityResize;
        screen_attach((__bridge void *) self.layer);
    }
    return self;
}

- (CGSize)pixels {
    const CGFloat s = self.contentScaleFactor;
    return CGSizeMake(round(self.bounds.size.width * s), round(self.bounds.size.height * s));
}

// ---- touches ---------------------------------------------------------------

// A touch on a web page is WebKit's, unless a finger is already on something of Android's.
- (UIView *)hitTest:(CGPoint)p withEvent:(UIEvent *)event {
    for (int i = 0; i < 10; i++) if (_fingers[i]) return self;
    const CGFloat s = self.contentScaleFactor;
    return web_at(p.x * s, p.y * s) ? nil : [super hitTest:p withEvent:event];
}

- (int)number:(UITouch *)touch {
    for (int i = 0; i < 10; i++) if (_fingers[i] == touch) return i;
    return -1;
}

- (void)send:(UITouch *)touch type:(enum lx_event_type)type number:(int)n {
    const CGPoint p = [touch preciseLocationInView:self];
    const CGFloat s = self.contentScaleFactor * 64;
    lx_post(&(struct lx_event) {.type = type, .id = n, .a = p.x * s, .b = p.y * s, .time_ns = monotonic(touch.timestamp)});
}
static void finish(void) { lx_post(&(struct lx_event) {.type = LX_EV_TOUCH_FRAME}); }

// For tests from the Mac: with LX_TAPS=1, which only a launch by devicectl can set, a file
// "taps" that appears in the app's folder has lines of X Y [TO_X TO_Y] in Android's pixels.
void taps_init(void) {
    if (!getenv("LX_TAPS")) return;
    NSString *path = [NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject stringByAppendingPathComponent:@"taps"];
    [NSThread detachNewThreadWithBlock:^{
        for (;; usleep(200000)) {
            NSString *all = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:NULL];
            if (!all.length) continue;
            [NSFileManager.defaultManager removeItemAtPath:path error:NULL];
            for (NSString *line in [all componentsSeparatedByString:@"\n"]) {
                double x, y, tx, ty;
                const int n = sscanf(line.UTF8String, "%lf %lf %lf %lf", &x, &y, &tx, &ty);
                if (n < 2 || (n == 2 && web_tap(x, y))) continue;
                lx_post(&(struct lx_event) {.type = LX_EV_TOUCH_DOWN, .a = x * 64, .b = y * 64}); finish();
                for (int i = 1; i <= 8; i++) {
                    usleep(10000);
                    if (n == 4) { lx_post(&(struct lx_event) {.type = LX_EV_TOUCH_MOVE, .a = (x + (tx - x) * i / 8) * 64, .b = (y + (ty - y) * i / 8) * 64}); finish(); }
                }
                lx_post(&(struct lx_event) {.type = LX_EV_TOUCH_UP}); finish();
                usleep(300000);
            }
        }
    }];
}

- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    for (UITouch *t in touches) {
        const int n = [self number:nil];
        if (n < 0) continue;
        _fingers[n] = t;
        [self send:t type:LX_EV_TOUCH_DOWN number:n];
    }
    finish();
}

// The digitizer measures more often than the screen is drawn; Android gets all
// of it, each at its time, and resamples itself. What one packet holds has to
// have happened at one moment.
- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    // At most one batch per tracked finger, even at 120 Hz.
    NSArray<UITouch *> *all[10];
    int numbers[10];
    NSUInteger count = 0, most = 0;
    for (UITouch *t in touches) {
        const int n = [self number:t];
        if (n < 0) continue;
        NSArray<UITouch *> *c = [event coalescedTouchesForTouch:t];
        if (!c.count) c = @[t];
        all[count] = c;
        numbers[count++] = n;
        most = MAX(most, c.count);
    }
    for (NSUInteger back = most; back-- > 0; ) {           // counted from the latest one
        for (NSUInteger i = 0; i < count; i++)
            if (back < all[i].count) [self send:all[i][all[i].count - 1 - back] type:LX_EV_TOUCH_MOVE number:numbers[i]];
        finish();
    }
}

- (void)lift:(NSSet<UITouch *> *)touches type:(enum lx_event_type)type {
    for (UITouch *t in touches) {
        const int n = [self number:t];
        if (n < 0) continue;
        [self send:t type:type number:n];
        _fingers[n] = nil;
    }
    finish();
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { [self lift:touches type:LX_EV_TOUCH_UP]; }
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { [self lift:touches type:LX_EV_TOUCH_CANCEL]; }

// ---- a keyboard ------------------------------------------------------------

- (BOOL)canBecomeFirstResponder { return YES; }

- (void)presses:(NSSet<UIPress *> *)presses down:(BOOL)down {
    for (UIPress *p in presses) {
        const int code = p.key ? linux_key_for_hid(p.key.keyCode) : 0;
        if (code) lx_post(&(struct lx_event) {.type = LX_EV_KEY, .a = code, .b = down, .time_ns = monotonic(p.timestamp)});
    }
}
- (void)pressesBegan:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event { [self presses:presses down:YES]; }
- (void)pressesEnded:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event { [self presses:presses down:NO]; }
- (void)pressesCancelled:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event { [self presses:presses down:NO]; }
@end
