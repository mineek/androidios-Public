#import "Chooser.h"
#import "SystemImage.h"
#include "Gsi.h"
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

@implementation Chooser {
    NSPopUpButton *_systems;
    NSSegmentedControl *_resolution, *_form;
    NSString *_directory;
    NSButton *_magisk;
    BOOL _rooted;
    StartSystem _start;
}

- (instancetype)initWithDirectory:(NSString *)directory start:(StartSystem)start {
    if (!(self = [super initWithFrame:NSMakeRect(0, 0, 420, 400)])) return nil;
    _start = [start copy];
    _directory = [directory copy];
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    _systems = [NSPopUpButton new];
    [_systems addItemWithTitle:@"Android 16 · AOSP"];
    _systems.lastItem.representedObject = @"stock";
    for (NSString *identifier in [NSFileManager.defaultManager contentsOfDirectoryAtPath:directory error:NULL]) {
        if (![[NSUUID alloc] initWithUUIDString:identifier]) continue;
        NSString *root = [directory stringByAppendingPathComponent:identifier];
        NSString *name = [NSString stringWithContentsOfFile:[root stringByAppendingPathComponent:imageNameFile]
            encoding:NSUTF8StringEncoding error:NULL];
        if (!name.length) continue;
        NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:name action:nil keyEquivalent:@""];
        item.representedObject = identifier;
        [_systems.menu addItem:item];
        if ([identifier isEqual:[defaults stringForKey:@"System"]]) [_systems selectItem:item];
    }
    _systems.lineBreakMode = NSLineBreakByTruncatingMiddle;
    _resolution = [NSSegmentedControl segmentedControlWithLabels:@[@"1080 × 2160", @"810 × 1620"]
        trackingMode:NSSegmentSwitchTrackingSelectOne target:nil action:nil];
    _resolution.selectedSegment = [defaults boolForKey:@"Reduced"];
    // Windows and a mouse. A system stays the same, and can be a phone again the next time.
    _form = [NSSegmentedControl segmentedControlWithLabels:@[@"Phone", @"Desktop"]
        trackingMode:NSSegmentSwitchTrackingSelectOne target:self action:@selector(formChanged:)];
    _form.selectedSegment = [defaults boolForKey:@"Desktop"];
    _magisk = [NSButton checkboxWithTitle:@"Enable Magisk for this system" target:nil action:nil];
    _systems.target = self;
    _systems.action = @selector(systemChanged:);
    [self systemChanged:nil];
    NSImageView *icon = [NSImageView imageViewWithImage:NSApp.applicationIconImage];
    icon.imageScaling = NSImageScaleProportionallyUpOrDown;
    NSTextField *title = [NSTextField labelWithString:@"Androidios"];
    title.font = [NSFont boldSystemFontOfSize:24];
    NSButton *run = [NSButton buttonWithTitle:@"Start Android" target:self action:@selector(run:)];
    run.keyEquivalent = @"\r";
    NSButton *add = [NSButton buttonWithTitle:@"Import System Image…" target:self action:@selector(choose:)];
    NSStackView *stack = [NSStackView stackViewWithViews:@[icon, title, _systems, _form, _resolution, _magisk, run, add]];
    stack.orientation = NSUserInterfaceLayoutOrientationVertical;
    stack.spacing = 12;
    [stack setCustomSpacing:24 afterView:title];
    [stack setCustomSpacing:20 afterView:_magisk];
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    [self addSubview:stack];
    [NSLayoutConstraint activateConstraints:@[
        [stack.centerXAnchor constraintEqualToAnchor:self.centerXAnchor],
        [stack.centerYAnchor constraintEqualToAnchor:self.centerYAnchor],
        [icon.widthAnchor constraintEqualToConstant:80],
        [icon.heightAnchor constraintEqualToConstant:80],
        [_systems.widthAnchor constraintEqualToConstant:300],
    ]];
    return self;
}

- (void)systemChanged:(id)sender {
    NSString *root = [_directory stringByAppendingPathComponent:_systems.selectedItem.representedObject];
    _rooted = gsi_is_rooted(root.fileSystemRepresentation);
    _magisk.state = _rooted ? NSControlStateValueOn : NSControlStateValueOff;
    // Desktop mode is part of images like LineageOS. The AOSP one has none on its own screen, and Samsung has DeX.
    const BOOL can = [NSFileManager.defaultManager fileExistsAtPath:[root stringByAppendingPathComponent:imageNameFile]] &&
        ![NSFileManager.defaultManager fileExistsAtPath:[root stringByAppendingPathComponent:@"data/vendor/etc/vintf/manifest/ios-samsung.xml"]];
    [_form setEnabled:can forSegment:1];
    if (!can) _form.selectedSegment = 0;
    [self formChanged:nil];
}
- (void)formChanged:(id)sender {
    const BOOL desktop = _form.selectedSegment == 1;
    [_resolution setLabel:desktop ? @"Full Resolution" : @"1080 × 2160" forSegment:0];
    [_resolution setLabel:desktop ? @"Reduced" : @"810 × 1620" forSegment:1];
}
- (void)run:(id)sender {
    NSString *identifier = _systems.selectedItem.representedObject;
    BOOL reduced = _resolution.selectedSegment == 1, desktop = _form.selectedSegment == 1;
    BOOL enable = _magisk.state == NSControlStateValueOn;
    if (enable == _rooted) {
        _start(identifier, nil, reduced, desktop, nil);
        return;
    }
    NSAlert *alert = NSAlert.new;
    alert.messageText = enable ? @"Enable Magisk for this Android system?" : @"Remove Magisk from this Android system?";
    alert.informativeText = enable
        ? @"Modules and apps you grant root can control Android and read its apps’ data. Only use trusted code. All systems share one Mac app sandbox. Grant access in Magisk’s Superuser tab. Zygisk is unsupported."
        : @"Android will start without Magisk and uninstall its app. Modules and settings are kept for the next time you enable Magisk.";
    [alert addButtonWithTitle:enable ? @"Enable and Start" : @"Remove and Start"];
    [alert addButtonWithTitle:@"Cancel"];
    [alert beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse result) {
        if (result == NSAlertFirstButtonReturn) self->_start(identifier, nil, reduced, desktop, @(enable));
        else [self systemChanged:nil];
    }];
}
- (void)choose:(id)sender {
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    panel.message = [NSBundle.mainBundle pathForResource:@"oneui" ofType:@"lxar"]
        ? @"Choose an Android 16 arm64 ext4 GSI or the S938BXXSEDZL1 One UI 9 image. Only import systems you trust."
        : @"Choose an Android 16 arm64 ext4 GSI. Only import systems you trust. Each system keeps its own apps and data.";
    panel.prompt = @"Import and Start";
    NSMutableArray *types = [NSMutableArray new];
    for (NSString *ext in @[@"img", @"7z", @"zip", @"gz", @"xz"]) [types addObject:[UTType typeWithFilenameExtension:ext]];
    panel.allowedContentTypes = types;
    [panel beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse result) {
        if (result == NSModalResponseOK) self->_start(NSUUID.UUID.UUIDString, panel.URL, self->_resolution.selectedSegment == 1, NO, nil);
    }];
}
@end
