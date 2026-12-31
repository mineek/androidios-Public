#import <Metal/Metal.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#import "Audio.h"
#import "Certificate.h"
#import "Picker.h"
#import "ScreenView.h"
#import "ScreenViewController.h"
#import "System.h"
#import "Web.h"
#include "Boot.h"
#include "android/graphics.h"
#include "android/packages.h"
#include "fs/lxdisplay.h"
#include "gpu/gpu.h"

@interface ScreenViewController () <UIDocumentPickerDelegate>
@end

static void halted(void) { dispatch_async(dispatch_get_main_queue(), ^{ exit(0); }); }     // powered off

// The display's refreshes, on a thread of their own: the main thread may be busy.
@interface Ticker : NSObject
@property (nonatomic) unsigned hertz;
@end
@implementation Ticker {
    BOOL _timing;
    unsigned _ticks;
    CFTimeInterval _start;
}
- (void)tick:(CADisplayLink *)link {
    graphics_vsync(monotonic(link.timestamp));
    if (!_timing) return;
    if (!_start) _start = link.timestamp;
    else if (++_ticks == 240) {
        dprintf(666, "DISPLAY: %.1f ticks/s\n", _ticks / (link.timestamp - _start));
        _start = link.timestamp;
        _ticks = 0;
    }
}
- (void)run {
    @autoreleasepool {
        const float most = self.hertz;
        _timing = getenv("LX_FRAME_TIMING") != NULL;
        CADisplayLink *link = [CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)];
        link.preferredFrameRateRange = CAFrameRateRangeMake(MIN(most, 80), most, most);
        [link addToRunLoop:NSRunLoop.currentRunLoop forMode:NSRunLoopCommonModes];
    }
    [NSRunLoop.currentRunLoop run];
}
@end

@implementation ScreenViewController {
    ScreenView *_screen;
    UIView *_pages;                        // behind it
    UIStackView *_status;
    UILabel *_label;
    UIProgressView *_bar;
    UIActivityIndicatorView *_spinner;
    BOOL _started, _menuFirst, _running, _reduced;
    unsigned _hertz;
    UIAlertController *_installing;
}

+ (ScreenViewController *)shared {
    static ScreenViewController *shared; static dispatch_once_t once;
    dispatch_once(&once, ^{ shared = [ScreenViewController new]; });
    return shared;
}
- (BOOL)prefersStatusBarHidden { return YES; }
// The first swipe from an edge is Android's, only a second one iOS's. A home indicator that hides
// itself would end that: with it, iOS takes every swipe.
- (BOOL)prefersHomeIndicatorAutoHidden { return NO; }
- (UIRectEdge)preferredScreenEdgesDeferringSystemGestures { return UIRectEdgeAll; }
// Android turns the picture itself, as on any phone.
- (UIInterfaceOrientationMask)supportedInterfaceOrientations { return UIInterfaceOrientationMaskPortrait; }
- (BOOL)shouldAutorotate { return NO; }
- (void)setVisible:(BOOL)visible {
    _visible = visible;
    gpu_pause(!visible);
}

- (void)viewDidLoad {
    [super viewDidLoad];
    _visible = YES;
    self.view.backgroundColor = UIColor.blackColor;
    _screen = [ScreenView new];
    taps_init();
    _pages = [UIView new];
    _pages.clipsToBounds = YES;
    [self.view addSubview:_pages];
    [self.view addSubview:_screen];

    _label = [UILabel new];
    _label.textColor = UIColor.lightGrayColor;
    _label.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
    _label.numberOfLines = 0;
    _label.textAlignment = NSTextAlignmentCenter;
    _bar = [[UIProgressView alloc] initWithProgressViewStyle:UIProgressViewStyleDefault];
    _bar.hidden = YES;
    _spinner = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleLarge];
    _spinner.color = UIColor.whiteColor;
    [_spinner startAnimating];
    _status = [[UIStackView alloc] initWithArrangedSubviews:@[_spinner, _label, _bar]];
    _status.axis = UILayoutConstraintAxisVertical;
    _status.spacing = 20;
    _status.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:_status];
    [NSLayoutConstraint activateConstraints:@[
        [_status.centerXAnchor constraintEqualToAnchor:self.view.centerXAnchor],
        [_status.centerYAnchor constraintEqualToAnchor:self.view.centerYAnchor],
        [_status.widthAnchor constraintEqualToConstant:280],
    ]];
}

- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    if (_started || self.view.bounds.size.width < 1) return;
    _started = YES;
    // Android's screen begins below the camera.
    _screen.frame = UIEdgeInsetsInsetRect(self.view.bounds, UIEdgeInsetsMake(self.view.window.safeAreaInsets.top, 0, 0, 0));
    _pages.frame = _screen.frame;
    if (getenv("LX_SYSTEM") && [@[@"menu", @"images", @"browse"] containsObject:@(getenv("LX_SYSTEM"))]) _menuFirst = YES;
    if (_menuFirst) [System menuFrom:self running:NO then:^{ [self start]; }]; else [self start];
}

- (void)configureDisplay {
    // Apply the selection made in the pre-boot menu. Touches, WebKit and
    // Android density all use this same scale so the layout stays stable.
    _reduced = System.reducedResolution;
    if (_reduced) _screen.contentScaleFactor *= 0.75;
    const CGSize p = _screen.pixels;
    const CGFloat scale = _screen.contentScaleFactor;
    // iPhones have 460 pixels per inch at a scale of 3, iPads 264 at 2.
    const BOOL pad = UIDevice.currentDevice.userInterfaceIdiom == UIUserInterfaceIdiomPad;
    const unsigned dpi = scale * (pad ? 132 : 153.4);
    _hertz = (unsigned) self.view.window.windowScene.screen.maximumFramesPerSecond;
    if (!_hertz) _hertz = 60;
    lx_configure(p.width, p.height, dpi * 120 / 160, _hertz * 1000, true);
    graphics_screen(p.width, p.height, dpi, _hertz * 1000);
}
- (void)system {
    if (!_started) _menuFirst = YES;
    else if (_running) [System menuFrom:self running:YES then:^{ [self->_screen becomeFirstResponder]; }];
}

// ---- status ----------------------------------------------------------------

- (void)show:(NSString *)text progress:(double)done {
    if (text) _label.text = text;
    if (done >= 0) { _bar.hidden = NO; _bar.progress = done; }
}
- (void)fail:(NSString *)text {
    _status.hidden = NO; _bar.hidden = YES; [_spinner stopAnimating];
    [self.view bringSubviewToFront:_status];
    _label.text = text;
}
// Another system image has its Java code compiled when it starts for the first time, before there is a picture.
- (void)hideStatusWhen:(NSString *)compiled {
    if ([NSFileManager.defaultManager fileExistsAtPath:compiled]) { _status.hidden = YES; [_spinner stopAnimating]; return; }
    _bar.hidden = YES; _label.text = @"Compiling Android for this device\n\nThis happens once and takes a minute or two. Leave the app open.";
    [self.view bringSubviewToFront:_status];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self hideStatusWhen:compiled]; });
}
- (void)warnSlow:(NSString *)reason {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Android will be slow"
        message:[@"iOS refused the precompiled programs, so they are interpreted. Check that the tool that installed the app also signed its Frameworks folder.\n\n" stringByAppendingString:reason]
        preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"Continue" style:UIAlertActionStyleDefault handler:nil]];
    [self presentViewController:alert animated:YES completion:nil];
}

// ---- files -----------------------------------------------------------------

static void installed(void *arg, bool ok, const char *text) {
    NSString *name = CFBridgingRelease(arg), *what = @(text);
    dprintf(666, "INSTALL: %s: %s %s\n", name.UTF8String, ok ? "ok" : "failed", text);
    dispatch_async(dispatch_get_main_queue(), ^{
        ScreenViewController *c = ScreenViewController.shared;
        void (^tell)(void) = ^{
            if (ok) return;                // Android says that itself
            UIAlertController *alert = [UIAlertController alertControllerWithTitle:[name stringByAppendingString:@" was not installed"]
                message:what preferredStyle:UIAlertControllerStyleAlert];
            [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
            [c presentViewController:alert animated:YES completion:nil];
        };
        if (c->_installing && c.presentedViewController == c->_installing) [c dismissViewControllerAnimated:YES completion:tell]; else tell();
        c->_installing = nil;
    });
}

- (void)open:(NSURL *)file {
    if ([@[@"p12", @"pfx"] containsObject:file.pathExtension.lowercaseString]) { [Certificate import:file from:self]; return; }
    NSString *name = file.lastPathComponent;
    NSLog(@"INSTALL: opening %@", file);
    dprintf(666, "INSTALL: opening %s\n", name.UTF8String);
    if (!_installing) {
        UIAlertController *wait = [UIAlertController alertControllerWithTitle:@"Installing" message:[name stringByAppendingString:@"\n\nA large game can take a minute or two. Leave the app open."]
            preferredStyle:UIAlertControllerStyleAlert];
        _installing = wait;
        if (self.presentedViewController) [self dismissViewControllerAnimated:NO completion:^{ [self presentViewController:wait animated:YES completion:nil]; }];
        else [self presentViewController:wait animated:YES completion:nil];
    }
    const BOOL scoped = [file startAccessingSecurityScopedResource];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        // It may still be in the cloud, or belong to another app: this waits until it is there.
        __block int fd = -1, problem = 0;
        NSError *error = nil;
        [[NSFileCoordinator new] coordinateReadingItemAtURL:file options:NSFileCoordinatorReadingWithoutChanges error:&error byAccessor:^(NSURL *url) {
            fd = open(url.fileSystemRepresentation, O_RDONLY | O_CLOEXEC); problem = errno;
        }];
        if (scoped) [file stopAccessingSecurityScopedResource];
        file_picker_done(file);            // it stays readable while it is open
        void *arg = (void *) CFBridgingRetain(name);
        if (fd < 0) installed(arg, false, error ? error.localizedDescription.UTF8String : strerror(problem));
        else packages_install(fd, name.UTF8String, installed, arg);
    });
}

// "Install an App", from the menu of the app's icon.
- (void)choose {
    [self presentViewController:file_picker(self) animated:YES completion:nil];
}
- (void)documentPicker:(UIDocumentPickerViewController *)picker didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    // It is on its way out, but still presented.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2), dispatch_get_main_queue(), ^{ for (NSURL *url in urls) [self open:url]; });
}

// ---- start -----------------------------------------------------------------

- (void)start {
    [self configureDisplay];
    NSString *documents = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    NSString *driver = [NSBundle.mainBundle.privateFrameworksPath stringByAppendingPathComponent:@"libvulkan_kosmickrisp.dylib"];
    if (![MTLCreateSystemDefaultDevice() supportsFamily:MTLGPUFamilyMetal4]) { [self fail:@"Android's graphics need Metal 4:\nan iPhone 12 or newer."]; return; }
    UIApplication.sharedApplication.idleTimerDisabled = YES;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        struct rlimit limit;
        if (!getrlimit(RLIMIT_NOFILE, &limit)) { limit.rlim_cur = MIN(limit.rlim_max, 10240); setrlimit(RLIMIT_NOFILE, &limit); }
        // The runtime logs to descriptor 666. The log is visible in Files.
        NSString *log = [documents stringByAppendingPathComponent:@"android.log"];
        rename(log.fileSystemRepresentation, [log stringByAppendingString:@".old"].fileSystemRepresentation);
        int fd = open(log.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
        if (fd >= 0) { dup2(fd, 666); close(fd); }
        setenv("LX_LOG", "W", 0);
        dprintf(666, "DISPLAY: %u Hz requested, %s resolution\n", self->_hertz,
            self->_reduced ? "reduced" : "native");

        NSString *error = [System prepare], *root = System.root;
        if (!error) {
            dispatch_sync(dispatch_get_main_queue(), ^{ web_start(self->_pages, self->_screen.contentScaleFactor, System.webList); });
            NSString *tmp = NSTemporaryDirectory();
            if ([tmp hasPrefix:@"/private/var/"]) tmp = [tmp substringFromIndex:@"/private".length];
#if TARGET_OS_MACCATALYST
            tmp = @"/tmp/an-";                                   // the Mac's own path is too long for a socket
#endif
            NSString *caches = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES).firstObject;
            setenv("MESA_SHADER_CACHE_DIR", caches.fileSystemRepresentation, 1);
            struct boot_config config = {
                .root = [root stringByAppendingPathComponent:@"data"].fileSystemRepresentation,
                .packs = NSBundle.mainBundle.privateFrameworksPath.fileSystemRepresentation,
                .index = [NSBundle.mainBundle pathForResource:@"native" ofType:@"idx"].fileSystemRepresentation,
                .gpu = driver.fileSystemRepresentation,
                .socket_prefix = [tmp stringByAppendingString:@"s"].fileSystemRepresentation,
                .reduced_resolution = self->_reduced,
                .refresh_hz = self->_hertz,
                .halted = halted,
            };
            [Certificate load:caches];
            // One UI's EthernetTracker subscribes to route notifications at boot.
            if ([NSFileManager.defaultManager fileExistsAtPath:[root stringByAppendingPathComponent:@"data/vendor/etc/vintf/manifest/ios-samsung.xml"]])
                setenv("ISH_NETLINK_STUB", "1", 1);
            const char *failure = boot_android(&config);
            if (failure) error = @(failure);
            dprintf(666, "NATIVE STATUS: %s\n", boot_native_status());
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            if (error) { [self fail:error]; return; }
            self->_running = YES;
            [self hideStatusWhen:[root stringByAppendingPathComponent:@"data/system/framework/arm64/boot.art"]];
            Ticker *ticker = [Ticker new];
            ticker.hertz = self->_hertz;
            NSThread *ticks = [[NSThread alloc] initWithTarget:ticker selector:@selector(run) object:nil];
            ticks.name = @"vsync"; ticks.qualityOfService = NSQualityOfServiceUserInteractive;
            [ticks start];
            audio_start();
            NSString *native = @(boot_native_status());
            if (![NSCharacterSet.decimalDigitCharacterSet characterIsMember:[native characterAtIndex:0]]) [self warnSlow:native];
            else [Certificate lookIn:documents from:self];
            [self->_screen becomeFirstResponder];
        });
    });
}
@end
