// Web pages in the test program: LX_WEB is the file with the list of their stores. WebKit needs
// the main thread and a window, which is where nobody sees it.
#import <AppKit/AppKit.h>
#import "../app/Web.h"

@interface Behind : NSView
@end
@implementation Behind
- (BOOL)isFlipped { return YES; }
@end
// Pages behave otherwise in a window that is not in use.
@interface InUse : NSWindow
@end
@implementation InUse
- (BOOL)isKeyWindow { return YES; }
- (BOOL)isMainWindow { return YES; }
- (BOOL)canBecomeKeyWindow { return YES; }
- (NSWindowOcclusionState)occlusionState { return NSWindowOcclusionStateVisible; }
@end

void lx_web_main(const char *list, void (*guest)(void)) {
    @autoreleasepool {
        unsigned w = 1280, h = 800; double scale = 1;
        if (getenv("LX_SIZE")) sscanf(getenv("LX_SIZE"), "%ux%u@%lf", &w, &h, &scale);
        [NSApplication sharedApplication].activationPolicy = NSApplicationActivationPolicyAccessory;
        NSWindow *window = [[InUse alloc] initWithContentRect:NSMakeRect(-20000, -20000, w / scale, h / scale) styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        window.contentView = [[Behind alloc] initWithFrame:NSMakeRect(0, 0, w / scale, h / scale)];
        [window orderBack:nil];
        web_start(window.contentView, scale, @(list));       // the list
        guest();
        [NSApp run];
    }
}
