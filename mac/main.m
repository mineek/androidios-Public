#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/un.h>
#import "Audio.h"
#import "Boot.h"
#import "Display.h"
#import "Chooser.h"
#import "Web.h"
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include "android/boot.h"
#include "android/packages.h"
#import "SystemImage.h"
#include "Gsi.h"
#include "native/late.h"
#include "native/native.h"
#include "native/sign.h"

static NSWindow *window;
static BOOL smoke;
static void say(NSString *text) {
    dispatch_async(dispatch_get_main_queue(), ^{ window.title = text; });
}
static void progress(double done) { say([NSString stringWithFormat:@"Preparing Android  %.0f%%", done * 100]); }
static void halted(void) { dispatch_async(dispatch_get_main_queue(), ^{ [NSApp terminate:nil]; }); }
static void fail(NSString *reason) {
    dprintf(666, "START FAILED: %s\n", reason.UTF8String);
    if (smoke) exit(1);
    NSAlert *alert = [NSAlert new];
    alert.messageText = @"Android could not start";
    alert.informativeText = reason;
    [alert runModal];
    [NSApp terminate:nil];
}

static void installed(void *context, bool ok, const char *text) {
    NSString *name = CFBridgingRelease(context), *detail = @(text);
    dispatch_async(dispatch_get_main_queue(), ^{
        window.title = @"Androidios";
        if (!ok) {
            NSAlert *alert = [NSAlert new];
            alert.messageText = [name stringByAppendingString:@" could not be installed"];
            alert.informativeText = detail;
            [alert beginSheetModalForWindow:window completionHandler:nil];
        }
    });
}

static NSString *launch(NSString *root, BOOL reduced, unsigned hz, unsigned desktop) {
    NSBundle *bundle = NSBundle.mainBundle;
    NSString *fw = bundle.privateFrameworksPath;
    NSString *cache = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES).firstObject;
    NSString *sockets = [NSTemporaryDirectory() stringByAppendingPathComponent:@"sockets"];
    NSFileManager *files = NSFileManager.defaultManager;
    [files removeItemAtPath:sockets error:NULL];
    NSError *problem = nil;
    if (![files createDirectoryAtPath:sockets withIntermediateDirectories:YES attributes:nil error:&problem])
        return problem.localizedDescription;
    NSString *prefix = [sockets stringByAppendingPathComponent:@"s"];
    if (strlen(prefix.fileSystemRepresentation) + 14 >= sizeof(((struct sockaddr_un *)0)->sun_path))
        prefix = [NSTemporaryDirectory() stringByAppendingPathComponent:@"s"];
    if (strlen(prefix.fileSystemRepresentation) + 14 >= sizeof(((struct sockaddr_un *)0)->sun_path))
        return @"The sandbox temporary directory is too long for Android sockets.";
    setenv("MESA_SHADER_CACHE_DIR", cache.fileSystemRepresentation, 1);
    // One UI's EthernetTracker subscribes to route notifications at boot.
    if ([files fileExistsAtPath:[root stringByAppendingPathComponent:@"data/vendor/etc/vintf/manifest/ios-samsung.xml"]]) {
        setenv("ISH_NETLINK_STUB", "1", 1);
        if ([files fileExistsAtPath:[root stringByAppendingPathComponent:@"data/vendor/etc/ios/scudo-va-bits"]])
            native_use_wide_allocator();
        // Samsung starts dozens of Java services together. Keep their default
        // worker pools small. Threads still run on all of the Mac's cores.
        setenv("LINUXRUNNER_CPU_CORES", "4", 0);
    }
    struct boot_config config = {
        .root = [root stringByAppendingPathComponent:@"data"].fileSystemRepresentation,
        .packs = fw.fileSystemRepresentation,
        .index = [bundle pathForResource:@"native" ofType:@"idx"].fileSystemRepresentation,
        .gpu = [fw stringByAppendingPathComponent:@"libvulkan_kosmickrisp.dylib"].fileSystemRepresentation,
        .socket_prefix = prefix.fileSystemRepresentation,
        .reduced_resolution = reduced && !desktop, .refresh_hz = hz, .desktop_dpi = desktop, .halted = halted,
    };
    if (smoke) {
        NSString *props = [NSString stringWithContentsOfFile:[root stringByAppendingPathComponent:@"data/system/build.prop"]
            encoding:NSUTF8StringEncoding error:NULL];
        for (NSString *line in [props componentsSeparatedByString:@"\n"])
            if ([line hasPrefix:@"ro.system.build.fingerprint="]) dprintf(666, "TEST: %s\n", line.UTF8String);
    }
    if (!native_init(config.packs, config.index)) return @(boot_native_status());
    native_use_memory_cache();
    late_init([cache stringByAppendingPathComponent:@"Translated"].fileSystemRepresentation, sign_macho);
    char error[512] = "";
    if (!sign_available()) return @"The macOS code signer is unavailable.";
    if (strcmp(late_status(), "ready") || !late_test(error, sizeof error))
        return [NSString stringWithFormat:@"Cannot prepare native Android programs. %s", error[0] ? error : late_status()];
    const char *failure = boot_android(&config);
    return failure ? @(failure) : nil;
}

@interface Host : NSObject <NSApplicationDelegate, NSWindowDelegate>
@end
@implementation Host {
    Display *_display;
    NSString *_systems;
    BOOL _reduced, _desktop;
    NSMenu *_device;
    NSSize _size;
    void (^_filled)(void);                 // goes on when the window has the full screen, or cannot
}
- (void)menus {
    NSMenu *bar = NSMenu.new;
    NSMenu *app = NSMenu.new;
    [bar addItemWithTitle:@"" action:nil keyEquivalent:@""].submenu = app;
    [app addItemWithTitle:@"Hide Androidios" action:@selector(hide:) keyEquivalent:@"h"];
    [app addItemWithTitle:@"Quit Androidios" action:@selector(terminate:) keyEquivalent:@"q"];
    _device = [[NSMenu alloc] initWithTitle:@"Android"];
    [bar addItemWithTitle:@"" action:nil keyEquivalent:@""].submenu = _device;
    _device.autoenablesItems = NO;
    [_device addItemWithTitle:@"Install APK…" action:@selector(install:) keyEquivalent:@"o"].target = self;
    NSMenuItem *adb = [_device addItemWithTitle:@"Copy ADB Connect Command" action:@selector(copyADB:) keyEquivalent:@""];
    adb.target = self;
    adb.toolTip = @"Enable USB debugging in Android’s Developer options after each boot, then paste into Terminal.";
    [_device addItem:NSMenuItem.separatorItem];
    NSArray *titles = @[@"Back", @"Home", @"Recent Apps", @"Power"];
    NSArray *shortcuts = @[@"[", @"1", @"2", @"p"];
    int codes[] = {158, 172, 580, 116};
    for (unsigned i = 0; i < titles.count; i++) {
        NSMenuItem *button = [_device addItemWithTitle:titles[i] action:@selector(button:) keyEquivalent:shortcuts[i]];
        button.target = self;
        button.tag = codes[i];
    }
    for (NSMenuItem *item in _device.itemArray) item.enabled = NO;
    NSMenu *windows = [[NSMenu alloc] initWithTitle:@"Window"];
    [bar addItemWithTitle:@"" action:nil keyEquivalent:@""].submenu = windows;
    [windows addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
    [windows addItemWithTitle:@"Enter Full Screen" action:@selector(toggleFullScreen:) keyEquivalent:@"f"].keyEquivalentModifierMask =
        NSEventModifierFlagControl | NSEventModifierFlagCommand;
    [windows addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"];
    NSApp.mainMenu = bar;
    NSApp.windowsMenu = windows;
}
- (void)button:(NSMenuItem *)item { androidButton((int)item.tag); }
- (void)copyADB:(id)sender {
    NSPasteboard *board = NSPasteboard.generalPasteboard;
    [board clearContents];
    [board setString:@"adb connect 127.0.0.1:" MAC_ADB_PORT forType:NSPasteboardTypeString];
}
- (void)install:(id)sender {
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    NSMutableArray *types = [NSMutableArray new];
    for (NSString *ext in @[@"apk", @"apks", @"apkm", @"xapk"]) [types addObject:[UTType typeWithFilenameExtension:ext]];
    panel.allowedContentTypes = types;
    panel.prompt = @"Install";
    [panel beginSheetModalForWindow:window completionHandler:^(NSModalResponse result) {
        if (result != NSModalResponseOK) return;
        NSURL *url = panel.URL;
        NSString *name = url.lastPathComponent;
        window.title = [@"Installing " stringByAppendingString:name];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            BOOL scoped = [url startAccessingSecurityScopedResource];
            int fd = open(url.fileSystemRepresentation, O_RDONLY | O_CLOEXEC);
            int err = errno;
            if (scoped) [url stopAccessingSecurityScopedResource];
            void *context = (void *)CFBridgingRetain(name);
            if (fd < 0) installed(context, false, strerror(err));
            else packages_install(fd, name.UTF8String, installed, context);
        });
    }];
}
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app { return YES; }
- (void)windowDidEnterFullScreen:(NSNotification *)n {
    if (_filled && !_display) _filled();
}
- (void)windowDidFailToEnterFullScreen:(NSWindow *)w { if (_filled && !_display) _filled(); }
- (void)windowDidResignKey:(NSNotification *)n { [_display releaseInput]; }
- (void)applicationDidFinishLaunching:(NSNotification *)note {
    smoke = [NSProcessInfo.processInfo.arguments containsObject:@"--smoke"];
    NSString *support = NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES).firstObject;
    _systems = [support stringByAppendingPathComponent:smoke ? @"Tests" : @"Systems"];
    NSError *error = nil;
    if (![NSFileManager.defaultManager createDirectoryAtPath:_systems withIntermediateDirectories:YES attributes:nil error:&error])
        return fail(error.localizedDescription);
    int lock = open([support stringByAppendingPathComponent:@".lock"].fileSystemRepresentation, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) return fail(@"Another copy of Androidios is using this system.");
    struct rlimit limit;
    if (!getrlimit(RLIMIT_NOFILE, &limit)) {
        limit.rlim_cur = MIN(limit.rlim_max, 10240);
        setrlimit(RLIMIT_NOFILE, &limit);
    }
    if (smoke) {
        dup2(STDERR_FILENO, 666);
        setenv("LX_FRAME_TIMING", "1", 1);
        setenv("LX_LOG", "I", 1);
    } else {
        NSString *log = [support stringByAppendingPathComponent:@"android.log"];
        rename(log.fileSystemRepresentation, [log stringByAppendingString:@".old"].fileSystemRepresentation);
        int fd = open(log.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0600);
        if (fd >= 0) { dup2(fd, 666); close(fd); }
        setenv("LX_LOG", "W", 0);
    }
    if (![MTLCreateSystemDefaultDevice() supportsFamily:MTLGPUFamilyMetal4]) return fail(@"A Mac with Metal 4 is required.");
    CGFloat h = MIN(820, NSScreen.mainScreen.visibleFrame.size.height - 70);
    [self menus];
    _size = NSMakeSize(h/2, h);
    window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0,0,420,400)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
        backing:NSBackingStoreBuffered defer:NO];
    window.delegate = self;
    window.contentMinSize = NSMakeSize(340,360);
    [window center];
    [NSApp activate];
    if (smoke) {
        NSURL *image = [NSBundle.mainBundle URLForResource:@"test" withExtension:@"img"];
        BOOL oneUI = [NSProcessInfo.processInfo.arguments containsObject:@"--oneui"];
        BOOL custom = image || oneUI || [NSProcessInfo.processInfo.arguments containsObject:@"--lineage"];
        NSString *identifier = oneUI ? @"oneui" : custom ? @"custom" : @"stock";
        NSString *testRoot = [_systems stringByAppendingPathComponent:identifier];
        if (image || [NSProcessInfo.processInfo.arguments containsObject:@"--fresh"]) {
            web_erase([testRoot stringByAppendingString:@".web"]);
            if ([NSFileManager.defaultManager fileExistsAtPath:testRoot] &&
                ![NSFileManager.defaultManager removeItemAtPath:testRoot error:&error]) return fail(error.localizedDescription);
            [NSFileManager.defaultManager removeItemAtPath:[testRoot stringByAppendingString:@".new"] error:NULL];
        }
        if (custom && !image && ![NSFileManager.defaultManager fileExistsAtPath:[testRoot stringByAppendingPathComponent:imageNameFile]])
            return fail(@"No imported test system.");
        _reduced = [NSProcessInfo.processInfo.arguments containsObject:@"--reduced"];
        _desktop = custom && [NSProcessInfo.processInfo.arguments containsObject:@"--desktop"];
        if (custom) {
            [self start:identifier image:image magisk:nil];
            return;
        }
    }
    window.title = @"Choose an Android system";
    window.contentView = [[Chooser alloc] initWithDirectory:_systems start:^(NSString *identifier, NSURL *image, BOOL reduced, BOOL desktop, NSNumber *magisk) {
        if (!smoke) { self->_reduced = reduced; self->_desktop = desktop; }
        [self start:identifier image:image magisk:magisk];
    }];
    [window makeKeyAndOrderFront:nil];
    if (smoke) dispatch_async(dispatch_get_main_queue(), ^{ [(Chooser *)window.contentView run:nil]; });
}
- (void)start:(NSString *)identifier image:(NSURL *)image magisk:(NSNumber *)choice {
    NSString *root = [_systems stringByAppendingPathComponent:identifier];
    if (smoke) {
        NSArray *args = NSProcessInfo.processInfo.arguments;
        if ([args containsObject:@"--magisk"]) choice = @YES;
        if ([args containsObject:@"--no-magisk"]) choice = @NO;
    }
    const BOOL full = (window.styleMask & NSWindowStyleMaskFullScreen) != 0;
    if (_desktop) {
        // All that a full screen has below the camera, with as many pixels as the Mac shows. How much
        // that is, is only certain once the window is there.
        NSScreen *screen = window.screen ?: NSScreen.mainScreen;
        NSSize size = full ? window.contentView.bounds.size : NSMakeSize(screen.frame.size.width, screen.frame.size.height - screen.safeAreaInsets.top);
        if (!full) {
            window.contentMinSize = NSMakeSize(round(size.width / 3), round(size.height / 3));
            [window setContentSize:NSMakeSize(round(size.width * 0.75), round(size.height * 0.75))];
            [window center];
            window.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
            if (!_filled && (!smoke || [NSProcessInfo.processInfo.arguments containsObject:@"--fullscreen"])) {
                NSView *black = [[NSView alloc] initWithFrame:NSZeroRect];
                black.wantsLayer = YES;
                black.layer.backgroundColor = NSColor.blackColor.CGColor;
                window.contentView = black;
                window.title = @"Preparing Android";
                [window makeKeyAndOrderFront:nil];
                __weak Host *me = self;
                _filled = ^{ [me start:identifier image:image magisk:choice]; };
                [window toggleFullScreen:nil];
                return;
            }
        }
        _display = [[Display alloc] initWithDesktop:size scale:MAX(1, screen.backingScaleFactor * (_reduced ? 0.75 : 1))];
        window.contentAspectRatio = size;
    } else {
        window.contentMinSize = NSMakeSize(220,440);
        [window setContentSize:_size];
        window.contentAspectRatio = NSMakeSize(1,2);
        _display = [[Display alloc] initWithSize:_size reduced:_reduced];
    }
    if (!full) [window center];
    window.contentView = _display;
    [window makeKeyAndOrderFront:nil];
    [window makeFirstResponder:_display];
    window.title = @"Preparing Android";
    unsigned hz = (unsigned)window.screen.maximumFramesPerSecond ?: 60;
    if (smoke) window.ignoresMouseEvents = YES;    // tests send their own
    [_display startAtRate:hz webList:[root stringByAppendingString:@".web"]];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            NSString *problem;
            if (image) {
                BOOL scoped = [image startAccessingSecurityScopedResource];
                NSString *stage = [self->_systems stringByAppendingPathComponent:@".import"];
                problem = importSystem(image, stage, progress);
                if (scoped) [image stopAccessingSecurityScopedResource];
                if (!problem && rename(stage.fileSystemRepresentation, root.fileSystemRepresentation)) problem = @(strerror(errno));
            } else problem = prepareSystem(root, say, progress);
            if (!problem && choice && gsi_is_rooted(root.fileSystemRepresentation) != choice.boolValue) {
                char error[300] = "";
                if (!gsi_root(root.fileSystemRepresentation, choice.boolValue, error, sizeof error))
                    problem = error[0] ? @(error) : @"Could not change Magisk for this system.";
            }
            if (!problem) {
                say(@"Starting Android");
                problem = launch(root, self->_reduced, hz, self->_display.desktopDPI);
            }
            dispatch_async(dispatch_get_main_queue(), ^{
                if (problem) return fail(problem);
                if (!smoke) {
                    [NSUserDefaults.standardUserDefaults setObject:identifier forKey:@"System"];
                    [NSUserDefaults.standardUserDefaults setBool:self->_reduced forKey:@"Reduced"];
                    [NSUserDefaults.standardUserDefaults setBool:self->_desktop forKey:@"Desktop"];
                }
                for (NSMenuItem *item in self->_device.itemArray) item.enabled = YES;
                [self showCompilation:root];
                audio_start();
                if (smoke) [self exerciseDisplay];
            });
        }
    });
}
// tests/mac.py waits for the launcher, then requests a drag through the
// normal AppKit input path. No access to other windows or real input.
- (void)exerciseDisplay {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        int command = getchar();
        // The mouse of desktop mode: m(ove), d(own), (dra)g, u(p), r(ight click) with a place in Android's points, w(heel) with a distance.
        for (char line[80]; self->_desktop && command != 's' && command != 'q' && command != EOF; command = getchar()) {
            double x = 0, y = 0;
            if (!fgets(line, sizeof line, stdin) || sscanf(line, "%lf %lf", &x, &y) != 2) continue;
            dispatch_sync(dispatch_get_main_queue(), ^{ [self mouse:command x:x y:y]; });
        }
        if (command == 'q') { halted(); return; }
        if (command != 's') return;
        // A notification shade can still be on top after boot completion.
        androidButton(172);
        sleep(2);
        dprintf(666, "TEST: swipe\n");
        for (int i = 0; i <= 48; i++) {
            dispatch_sync(dispatch_get_main_queue(), ^{
                NSRect r = self->_display.bounds;
                NSPoint p = [self->_display convertPoint:NSMakePoint(NSMidX(r), r.size.height * (0.78 - 0.56 * i / 48)) toView:nil];
                NSEventType type = i == 0 ? NSEventTypeLeftMouseDown : i == 48 ? NSEventTypeLeftMouseUp : NSEventTypeLeftMouseDragged;
                NSEvent *event = [NSEvent mouseEventWithType:type location:p modifierFlags:0
                    timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:window.windowNumber
                    context:nil eventNumber:i clickCount:1 pressure:1];
                [window sendEvent:event];
            });
            usleep(10000);
        }
        usleep(700000);
        dprintf(666, "TEST: home\n");
        androidButton(172);
        sleep(2);
        halted();
    });
}
- (void)mouse:(int)what x:(double)x y:(double)y {
    const NSSize full = window.contentAspectRatio, size = _display.bounds.size;
    static NSPoint at;
    if (what != 'w') at = [_display convertPoint:NSMakePoint(x * size.width / full.width, y * size.height / full.height) toView:nil];
    NSEvent *(^event)(NSEventType) = ^(NSEventType type) {
        return [NSEvent mouseEventWithType:type location:at modifierFlags:0 timestamp:NSProcessInfo.processInfo.systemUptime
            windowNumber:window.windowNumber context:nil eventNumber:0 clickCount:1 pressure:1];
    };
    if (what == 'm') [_display mouseMoved:event(NSEventTypeMouseMoved)];
    if (what == 'g') [_display mouseDragged:event(NSEventTypeLeftMouseDragged)];
    if (what == 'd') [_display mouseDown:event(NSEventTypeLeftMouseDown)];
    if (what == 'u') [_display mouseUp:event(NSEventTypeLeftMouseUp)];
    if (what == 'r') { [_display rightMouseDown:event(NSEventTypeRightMouseDown)]; [_display rightMouseUp:event(NSEventTypeRightMouseUp)]; }
    if (what == 'w') {
        CGEventRef wheel = CGEventCreateScrollWheelEvent(NULL, kCGScrollEventUnitPixel, 2, (int32_t) y, (int32_t) x);
        [_display scrollWheel:[NSEvent eventWithCGEvent:wheel]];
        CFRelease(wheel);
    }
}
- (void)showCompilation:(NSString *)root {
    if ([NSFileManager.defaultManager fileExistsAtPath:[root stringByAppendingPathComponent:@"data/system/framework/arm64/boot.art"]]) {
        window.title = @"Androidios";
        return;
    }
    window.title = @"Compiling Android for the first time…";
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self showCompilation:root]; });
}
@end

int main(void) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        __attribute__((objc_precise_lifetime)) Host *host = [Host new];
        NSApp.delegate = host;
        [NSApp run];
    }
    return 0;
}
