#import <sqlite3.h>
#include <fcntl.h>
#include <sys/stat.h>
#import "Certificate.h"
#import "Picker.h"
#import "ScreenViewController.h"
#import "System.h"
#import "Web.h"
#include "Archive.h"
#include "Gsi.h"

static NSString *const custom = @"image";  // in root: the name of the image that it was installed from, if not the app's
static void progress(double done) { dispatch_async(dispatch_get_main_queue(), ^{ [ScreenViewController.shared show:nil progress:done]; }); }
static void say(NSString *text) { dispatch_async(dispatch_get_main_queue(), ^{ [ScreenViewController.shared show:text progress:-1]; }); }

static BOOL sql(NSString *path, NSString *commands) {
    sqlite3 *db = NULL;
    char *problem = NULL;
    const BOOL ok = sqlite3_open(path.fileSystemRepresentation, &db) == SQLITE_OK && sqlite3_exec(db, commands.UTF8String, NULL, NULL, &problem) == SQLITE_OK;
    if (!ok) dprintf(666, "DATABASE: %s\n", problem ?: sqlite3_errmsg(db));
    sqlite3_free(problem);
    sqlite3_close(db);
    return ok;
}

// The files of the app's own image that others need.
static NSString *unpack_parts(NSString *archive, char *error, unsigned size) {
    NSString *to = [NSTemporaryDirectory() stringByAppendingPathComponent:@"parts"];
    [NSFileManager.defaultManager removeItemAtPath:to error:nil];
    if (archive_unpack(archive.fileSystemRepresentation, to.fileSystemRepresentation, gsi_is_part, NULL, error, size)) return to;
    [NSFileManager.defaultManager removeItemAtPath:to error:nil];
    return nil;
}

// Unpacks the system image on the first launch, and when the app has a newer
// one; what the user has, /data, moves over to that. The database remembers the
// inode of its own file to notice copies; everything else in it stays valid.
static NSString *install_root(NSString *root) {
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *archive = [NSBundle.mainBundle pathForResource:@"android" ofType:@"lxar"], *index = [NSBundle.mainBundle pathForResource:@"native" ofType:@"idx"];
    if (!archive || !index) return @"The app was built without a system image.";
    struct archive_header h = {0};
    const int fd = open(archive.fileSystemRepresentation, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) { read(fd, &h, sizeof h); close(fd); }
    NSData *version = [NSData dataWithBytes:&h length:sizeof h];
    NSString *stamp = [root stringByAppendingPathComponent:@"version"];
    const BOOL old = [files fileExistsAtPath:[root stringByAppendingPathComponent:@"meta.db"]];
    if (old && [[NSData dataWithContentsOfFile:stamp] isEqual:version]) return nil;
    say(old ? @"Updating Android" : @"Preparing Android");
    if (old && [files fileExistsAtPath:[root stringByAppendingPathComponent:custom]]) {
        // Another image stays, with the new app's parts.
        char error[300] = "";
        NSString *parts = unpack_parts(archive, error, sizeof error);
        const BOOL ok = parts && gsi_update(root.fileSystemRepresentation, parts.fileSystemRepresentation, error, sizeof error);
        if (parts) [files removeItemAtPath:parts error:nil];
        if (ok) [version writeToFile:stamp atomically:YES];
        return ok ? nil : @(error);
    }

    NSString *fresh = [root stringByAppendingString:@".new"];
    // An update that was interrupted after /data had moved would lose it.
    NSString *moved = [fresh stringByAppendingPathComponent:@"moved"];
    NSData *unfinished = old ? [NSData dataWithContentsOfFile:moved] : nil, *newest = version;
    if (unfinished) version = unfinished;
    else {
        [files removeItemAtPath:fresh error:nil];
        [files createDirectoryAtPath:root.stringByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:nil];
        char error[256];
        if (!archive_unpack(archive.fileSystemRepresentation, fresh.fileSystemRepresentation, NULL, progress, error, sizeof error)) {
            const BOOL full = errno == ENOSPC;
            [files removeItemAtPath:fresh error:nil];
            return full ? @"There is not enough free space.\nAndroid needs about 4 GB." : @(error);
        }
        NSString *path = [fresh stringByAppendingPathComponent:@"meta.db"];
        struct stat st;
        if (stat(path.fileSystemRepresentation, &st) || !sql(path, [NSString stringWithFormat:@"update meta set db_inode = %llu", (unsigned long long) st.st_ino]))
            return @"The system image is damaged.";
        if (old) {
            // Paths are stored as they are, without an ending zero; '0' follows '/'.
            NSString *from = [root stringByAppendingPathComponent:@"meta.db"];
            NSString *commands = [NSString stringWithFormat:@"attach '%@' as o; begin;"
                "create temp table shift as select (select max(inode) from main.stats) as n;"
                "delete from main.paths where path = cast('/data' as blob) or (path >= cast('/data/' as blob) and path < cast('/data0' as blob));"
                "create temp table mine as select path, inode from o.paths where path = cast('/data' as blob) or (path >= cast('/data/' as blob) and path < cast('/data0' as blob));"
                "insert into main.stats select inode + (select n from shift), stat from o.stats where inode in (select inode from mine);"
                "insert into main.paths select path, inode + (select n from shift) from mine; commit;", [from stringByReplacingOccurrencesOfString:@"'" withString:@"''"]];
            if (!sql(path, commands)) return @"Your data could not be taken over.\nInstall the previous version of the app again.";
            [version writeToFile:moved atomically:YES];
        }
        [[NSURL fileURLWithPath:fresh] setResourceValue:@YES forKey:NSURLIsExcludedFromBackupKey error:nil];
    }
    if (old) {
        char problem[300] = "";
        if (gsi_is_rooted(root.fileSystemRepresentation) && !gsi_root(fresh.fileSystemRepresentation, true, problem, sizeof problem)) return @(problem);
        NSString *mine = [root stringByAppendingPathComponent:@"data/data"], *theirs = [fresh stringByAppendingPathComponent:@"data/data"];
        if ([files fileExistsAtPath:mine]) {
            [files removeItemAtPath:theirs error:nil];
            if (rename(mine.fileSystemRepresentation, theirs.fileSystemRepresentation)) return @"Your data could not be moved.";
        }
        [files removeItemAtPath:root error:nil];
    }
    [version writeToFile:[fresh stringByAppendingPathComponent:@"version"] atomically:YES];
    if (rename(fresh.fileSystemRepresentation, root.fileSystemRepresentation)) return @"The system folder could not be created.";
    return [version isEqual:newest] ? nil : install_root(root);
}

// ---- what is asked for ---------------------------------------------------------
// While Android runs, its files are in use. So an image is installed next to it, and a file says what to do at the next start.

static NSString *beside(NSString *what) { return [System.root stringByAppendingString:what]; }
static NSString *const next = @".next", *const erase = @".erase", *const builtin = @".builtin", *const root_on = @".root", *const root_off = @".unroot";

static NSString *do_pending(void) {
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *root = System.root, *old = beside(@".old");
    char error[300] = "";
    [files removeItemAtPath:old error:nil];
    [files removeItemAtPath:beside(@".install") error:nil];                 // was interrupted
    if ([files fileExistsAtPath:beside(next)]) {                            // complete: it was renamed to this
        say(@"Installing the new system");
        if ([files fileExistsAtPath:root] && rename(root.fileSystemRepresentation, old.fileSystemRepresentation)) return @"The old system could not be removed.";
        if (rename(beside(next).fileSystemRepresentation, root.fileSystemRepresentation)) return @"The new system could not be installed.";
        [files removeItemAtPath:beside(erase) error:nil]; [files removeItemAtPath:beside(builtin) error:nil];
        [files removeItemAtPath:old error:nil];
        web_erase(System.webList);
    }
    if ([files fileExistsAtPath:beside(builtin)]) {
        [files removeItemAtPath:root error:nil];
        web_erase(System.webList);
        [files removeItemAtPath:beside(builtin) error:nil]; [files removeItemAtPath:beside(erase) error:nil];
    }
    if ([files fileExistsAtPath:beside(erase)]) {
        say(@"Erasing all data");
        if ([files fileExistsAtPath:root] && !gsi_wipe(root.fileSystemRepresentation, error, sizeof error)) return @(error);
        web_erase(System.webList);
        [files removeItemAtPath:beside(erase) error:nil];
    }
    return nil;
}
// After the system is there: the app's own may just have been unpacked.
static NSString *do_root(void) {
    NSFileManager *files = NSFileManager.defaultManager;
    char error[300] = "";
    const BOOL on = [files fileExistsAtPath:beside(root_on)], off = [files fileExistsAtPath:beside(root_off)];
    if (!on && !off) return nil;
    [files removeItemAtPath:beside(root_on) error:nil]; [files removeItemAtPath:beside(root_off) error:nil];
    return gsi_root(System.root.fileSystemRepresentation, on, error, sizeof error) ? nil : @(error);
}

@interface System () <UIDocumentPickerDelegate>
@end
@implementation System {
    UIViewController *_from; BOOL _running; void (^_done)(void);
}
static System *shown;                      // the menu that is open
static NSString *const reducedResolutionKey = @"ReducedResolution";

+ (BOOL)reducedResolution { return [NSUserDefaults.standardUserDefaults boolForKey:reducedResolutionKey]; }

+ (NSString *)root {
    return [NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES).firstObject stringByAppendingPathComponent:getenv("LX_TEST_ROOT") ? @"test" : @"android"];
}
+ (NSString *)webList { return [self.root stringByAppendingString:@".web"]; }
+ (NSString *)prepare {
    // LX_TEST_ROOT: a system apart, to try things without touching the user's. It is gone after the next start without.
    if (!getenv("LX_TEST_ROOT")) web_erase([self.root.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"test.web"]);
    if (!getenv("LX_TEST_ROOT")) for (NSString *end in @[@"", @".new", @".old", @".next", @".install", @".erase", @".builtin", @".root", @".unroot"])
        [NSFileManager.defaultManager removeItemAtPath:[[self.root.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"test"] stringByAppendingString:end] error:nil];
    // For developers, who can start the app with an environment: erase, builtin, root, unroot, or the name of an image in Documents.
    const char *ask = getenv("LX_SYSTEM");
    if (ask && [@[@"erase", @"builtin", @"root", @"unroot"] containsObject:@(ask)]) [NSData.data writeToFile:beside([@"." stringByAppendingString:@(ask)]) atomically:YES];
    else if (ask && ![@[@"menu", @"images", @"browse"] containsObject:@(ask)]) {
        say(@"Installing");
        NSString *documents = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
        NSString *problem = [self install:[NSURL fileURLWithPath:[documents stringByAppendingPathComponent:@(ask)]] progress:nil];
        if (problem) return problem;
    }
    NSString *problem = do_pending() ?: install_root(self.root) ?: do_root();
    dprintf(666, "SYSTEM: %s, %s\n", problem ? problem.UTF8String : "ready", gsi_is_rooted(self.root.fileSystemRepresentation) ? "rooted" : "not rooted");
    return problem;
}

+ (void)menuFrom:(UIViewController *)controller running:(BOOL)running then:(void (^)(void))done {
    const char *page = getenv("LX_SYSTEM");
    if (shown || controller.presentedViewController) return;
    shown = [System new];
    shown->_from = controller; shown->_running = running; shown->_done = done;
    if (page && !strcmp(page, "images")) [shown pick]; else if (page && !strcmp(page, "browse")) [shown browse]; else [shown menu];
}
- (void)close { void (^done)(void) = _done; shown = nil; if (done) done(); }

- (void)ask:(NSString *)title text:(NSString *)text action:(NSString *)name then:(void (^)(void))act {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:title message:text preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:^(UIAlertAction *a) { [self close]; }]];
    [alert addAction:[UIAlertAction actionWithTitle:name style:UIAlertActionStyleDestructive handler:^(UIAlertAction *a) { act(); }]];
    [_from presentViewController:alert animated:YES completion:nil];
}
- (void)tell:(NSString *)title text:(NSString *)text then:(void (^)(void))then {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:title message:text preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) { then(); }]];
    [_from presentViewController:alert animated:YES completion:nil];
}
// Something is to be done at a start.
- (void)restart {
    if (!_running) { [self close]; return; }
    [self tell:@"Android has to restart" text:@"The app closes now. Open it again to go on." then:^{ exit(0); }];
}
- (void)mark:(NSString *)what { [NSData.data writeToFile:beside(what) atomically:YES]; [self restart]; }

- (void)menu {
    NSString *image = [NSString stringWithContentsOfFile:[System.root stringByAppendingPathComponent:custom] encoding:NSUTF8StringEncoding error:nil];
    UIAlertController *menu = [UIAlertController alertControllerWithTitle:@"Android System" message:image ? [@"Installed: " stringByAppendingString:image] : @"Installed: Android 16, from the app"
        preferredStyle:UIAlertControllerStyleAlert];
    [menu addAction:[UIAlertAction actionWithTitle:@"Display Performance…" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
        [self displayOptions];
    }]];
    if (gsi_is_rooted(System.root.fileSystemRepresentation)) [menu addAction:[UIAlertAction actionWithTitle:@"Remove Root…" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
        [self ask:@"Remove root?" text:@"Magisk no longer starts with Android, and its app is removed. Its modules and settings are kept until all data is erased." action:@"Remove" then:^{ [self mark:root_off]; }];
    }]];
    else [menu addAction:[UIAlertAction actionWithTitle:@"Root with Magisk…" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
        [self ask:@"Root Android with Magisk?" text:@"Apps that you allow it get full control of Android and of all apps’ data in it, but not of iOS. The Magisk app appears after the next start. Magisk does not ask when an app wants access: add the app on its Superuser page. Zygisk is not supported." action:@"Root" then:^{ [self mark:root_on]; }];
    }]];
    [menu addAction:[UIAlertAction actionWithTitle:@"Erase All Data…" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
        [self ask:@"Erase all data?" text:@"All apps, accounts, settings and files in Android are deleted. The system stays as it is." action:@"Erase" then:^{ [self mark:erase]; }];
    }]];
    [menu addAction:[UIAlertAction actionWithTitle:@"Install a System Image…" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) { [self pick]; }]];
    if (image) [menu addAction:[UIAlertAction actionWithTitle:@"Return to the App’s System…" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
        [self ask:@"Return to the app’s system?" text:@"The installed image and all apps, settings and files in Android are deleted." action:@"Return" then:^{ [self mark:builtin]; }];
    }]];
    [menu addAction:[UIAlertAction actionWithTitle:_running ? @"Close" : @"Start Android" style:UIAlertActionStyleCancel handler:^(UIAlertAction *a) { [self close]; }]];
    [_from presentViewController:menu animated:YES completion:nil];
}

- (void)displayOptions {
    const BOOL reduced = System.reducedResolution;
    UIAlertController *options = [UIAlertController alertControllerWithTitle:reduced ? @"Performance Mode" : @"Native Resolution"
        message:@"Performance mode draws 44% fewer pixels and limits refresh to 60 Hz. Text may look softer. Native resolution uses the full display."
        preferredStyle:UIAlertControllerStyleAlert];
    [options addAction:[UIAlertAction actionWithTitle:reduced ? @"Use Native Resolution" : @"Use Performance Mode"
        style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
            [NSUserDefaults.standardUserDefaults setBool:!reduced forKey:reducedResolutionKey];
            if (self->_running)
                [self tell:@"Display setting saved" text:@"The change takes effect the next time Android starts." then:^{ [self close]; }];
            else [self close];
        }]];
    [options addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:^(UIAlertAction *a) { [self close]; }]];
    [_from presentViewController:options animated:YES completion:nil];
}

- (void)pick {
    if (!Certificate.present) {
        [self tell:@"A certificate is needed" text:@"iOS only runs the programs of another system if they are signed with the certificate that this app was signed with. Open its .p12 file with this app first." then:^{ [self close]; }];
        return;
    }
    // Images in the app's own folder can be chosen right here.
    UIAlertController *list = [UIAlertController alertControllerWithTitle:@"Install a System Image" message:@"Images in the app’s folder in Files:" preferredStyle:UIAlertControllerStyleAlert];
    NSURL *documents = [NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory inDomains:NSUserDomainMask].firstObject;
    unsigned found = 0;
    for (NSURL *file in [NSFileManager.defaultManager contentsOfDirectoryAtURL:documents includingPropertiesForKeys:nil options:NSDirectoryEnumerationSkipsHiddenFiles error:nil]) {
        if (found == 8 || ![@[@"img", @"7z", @"zip", @"xz", @"gz"] containsObject:file.pathExtension.lowercaseString]) continue;
        found++;
        [list addAction:[UIAlertAction actionWithTitle:file.lastPathComponent style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) { [self confirm:file]; }]];
    }
    if (!found) { [self browse]; return; }
    [list addAction:[UIAlertAction actionWithTitle:@"Choose Another File…" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) { [self browse]; }]];
    [list addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:^(UIAlertAction *a) { [self close]; }]];
    [_from presentViewController:list animated:YES completion:nil];
}
- (void)browse { [_from presentViewController:file_picker(self) animated:YES completion:nil]; }
- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)picker { [self close]; }
- (void)documentPicker:(UIDocumentPickerViewController *)picker didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    NSURL *file = urls.firstObject;
    // The picker is on its way out, but still presented.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2), dispatch_get_main_queue(), ^{ [self confirm:file]; });
}
- (void)confirm:(NSURL *)file {
    [self ask:@"Install this system?" text:[file.lastPathComponent stringByAppendingString:@"\n\nIt replaces Android, and all apps, settings and files in it are deleted. It has to be a system image (GSI) of Android 16 for arm64."]
        action:@"Install" then:^{ [self install:file]; }];
}
- (void)install:(NSURL *)file {
    UIAlertController *wait = [UIAlertController alertControllerWithTitle:@"Installing" message:@"Leave the app open.\n\n" preferredStyle:UIAlertControllerStyleAlert];
    UIProgressView *bar = [[UIProgressView alloc] initWithProgressViewStyle:UIProgressViewStyleDefault];
    bar.translatesAutoresizingMaskIntoConstraints = NO;
    [wait.view addSubview:bar];
    [NSLayoutConstraint activateConstraints:@[[bar.leadingAnchor constraintEqualToAnchor:wait.view.leadingAnchor constant:24], [bar.trailingAnchor constraintEqualToAnchor:wait.view.trailingAnchor constant:-24],
        [bar.bottomAnchor constraintEqualToAnchor:wait.view.bottomAnchor constant:-28]]];
    [_from presentViewController:wait animated:YES completion:nil];
    const BOOL scoped = [file startAccessingSecurityScopedResource];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSString *problem = [System install:file progress:bar];
        if (scoped) [file stopAccessingSecurityScopedResource];
        file_picker_done(file);
        dispatch_async(dispatch_get_main_queue(), ^{
            [self->_from dismissViewControllerAnimated:YES completion:^{
                if (problem) [self tell:@"The system was not installed" text:problem then:^{ [self close]; }];
                else [self restart];
            }];
        });
    });
}

static __weak UIProgressView *install_bar;
static void install_progress(double done) { dispatch_async(dispatch_get_main_queue(), ^{ install_bar.progress = done; }); }
+ (NSString *)install:(NSURL *)file progress:(UIProgressView *)bar {
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *to = beside(@".install"), *archive = [NSBundle.mainBundle pathForResource:@"android" ofType:@"lxar"];
    char error[300] = "", *const why = error;
    install_bar = bar;
    [files removeItemAtPath:to error:nil];
    [files createDirectoryAtPath:to.stringByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:nil];
    NSString *parts = unpack_parts(archive, error, sizeof error);
    __block BOOL ok = NO; NSError *unreadable = nil;
    if (parts) [[NSFileCoordinator new] coordinateReadingItemAtURL:file options:NSFileCoordinatorReadingWithoutChanges error:&unreadable byAccessor:^(NSURL *url) {
        ok = gsi_install(url.fileSystemRepresentation, parts.fileSystemRepresentation, to.fileSystemRepresentation, NSTemporaryDirectory().fileSystemRepresentation, install_progress, why, 300);
    }];
    if (parts) [files removeItemAtPath:parts error:nil];
    dprintf(666, "SYSTEM: %s: %s\n", file.lastPathComponent.UTF8String, ok ? "ok" : unreadable ? unreadable.localizedDescription.UTF8String : error);
    if (ok) {
        struct archive_header h = {0};
        const int fd = open(archive.fileSystemRepresentation, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) { read(fd, &h, sizeof h); close(fd); }
        [[NSData dataWithBytes:&h length:sizeof h] writeToFile:[to stringByAppendingPathComponent:@"version"] atomically:YES];
        NSString *name = file.lastPathComponent;
        while ([@[@"img", @"7z", @"zip", @"xz", @"gz"] containsObject:name.pathExtension.lowercaseString]) name = name.stringByDeletingPathExtension;
        [name writeToFile:[to stringByAppendingPathComponent:custom] atomically:YES encoding:NSUTF8StringEncoding error:nil];
        [[NSURL fileURLWithPath:to] setResourceValue:@YES forKey:NSURLIsExcludedFromBackupKey error:nil];
        [files removeItemAtPath:beside(next) error:nil];
        if (!rename(to.fileSystemRepresentation, beside(next).fileSystemRepresentation)) return nil;
        snprintf(error, sizeof error, "The system folder could not be created.");
    }
    [files removeItemAtPath:to error:nil];
    return unreadable ? unreadable.localizedDescription : @(error);
}
@end
