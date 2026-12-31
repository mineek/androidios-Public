#import "SystemImage.h"
#include <sqlite3.h>
#include <fcntl.h>
#include <sys/stat.h>
#include "Archive.h"
#include "Gsi.h"

NSString *const imageNameFile = @"image";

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
    NSString *one = [NSBundle.mainBundle pathForResource:@"oneui" ofType:@"lxar"];
    if (archive_unpack(archive.fileSystemRepresentation, to.fileSystemRepresentation, gsi_is_part, NULL, error, size) &&
        (!one || archive_unpack(one.fileSystemRepresentation, [to stringByAppendingPathComponent:@"oneui"].fileSystemRepresentation,
                                NULL, NULL, error, size))) return to;
    [NSFileManager.defaultManager removeItemAtPath:to error:nil];
    return nil;
}

// A local One UI rebuild can change the allocator or zygote independently
// of the bundled AOSP archive. Other imports keep their existing stamp.
static NSData *systemVersion(NSString *root, NSString *archive) {
    NSMutableData *version = [NSMutableData data];
    NSString *marker = [root stringByAppendingPathComponent:@"data/vendor/etc/vintf/manifest/ios-samsung.xml"];
    NSString *one = [NSFileManager.defaultManager fileExistsAtPath:marker]
        ? [NSBundle.mainBundle pathForResource:@"oneui" ofType:@"lxar"] : nil;
    for (NSString *path in one ? @[archive, one] : @[archive]) {
        struct archive_header h = {0};
        const int fd = open(path.fileSystemRepresentation, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) { read(fd, &h, sizeof h); close(fd); }
        [version appendBytes:&h length:sizeof h];
    }
    return version;
}

// Unpacks the system image on the first launch, and when the app has a newer
// one; what the user has, /data, moves over to that. The database remembers the
// inode of its own file to notice copies; everything else in it stays valid.
NSString *prepareSystem(NSString *root, void (*say)(NSString *), void (*progress)(double)) {
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *archive = [NSBundle.mainBundle pathForResource:@"android" ofType:@"lxar"], *index = [NSBundle.mainBundle pathForResource:@"native" ofType:@"idx"];
    if (!archive || !index) return @"The app was built without a system image.";
    NSData *version = systemVersion(root, archive);
    NSString *stamp = [root stringByAppendingPathComponent:@"version"];
    const BOOL old = [files fileExistsAtPath:[root stringByAppendingPathComponent:@"meta.db"]];
    if (old && [[NSData dataWithContentsOfFile:stamp] isEqual:version]) return nil;
    say(old ? @"Updating Android" : @"Preparing Android");
    if (old && [files fileExistsAtPath:[root stringByAppendingPathComponent:imageNameFile]]) {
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
    return [version isEqual:newest] ? nil : prepareSystem(root, say, progress);
}

NSString *importSystem(NSURL *file, NSString *to, void (*progress)(double)) {
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *archive = [NSBundle.mainBundle pathForResource:@"android" ofType:@"lxar"];
    char error[300] = "", *const why = error;
    [files removeItemAtPath:to error:nil];
    [files createDirectoryAtPath:to.stringByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:nil];
    NSString *parts = unpack_parts(archive, error, sizeof error);
    __block BOOL ok = NO; NSError *unreadable = nil;
    if (parts) [[NSFileCoordinator new] coordinateReadingItemAtURL:file options:NSFileCoordinatorReadingWithoutChanges error:&unreadable byAccessor:^(NSURL *url) {
        ok = gsi_install(url.fileSystemRepresentation, parts.fileSystemRepresentation, to.fileSystemRepresentation, NSTemporaryDirectory().fileSystemRepresentation, progress, why, 300);
    }];
    if (parts) [files removeItemAtPath:parts error:nil];
    dprintf(666, "SYSTEM: %s: %s\n", file.lastPathComponent.UTF8String, ok ? "ok" : unreadable ? unreadable.localizedDescription.UTF8String : error);
    if (ok) {
        [systemVersion(to, archive) writeToFile:[to stringByAppendingPathComponent:@"version"] atomically:YES];
        NSString *name = file.lastPathComponent;
        while ([@[@"img", @"7z", @"zip", @"xz", @"gz"] containsObject:name.pathExtension.lowercaseString]) name = name.stringByDeletingPathExtension;
        [name writeToFile:[to stringByAppendingPathComponent:imageNameFile] atomically:YES encoding:NSUTF8StringEncoding error:nil];
        [[NSURL fileURLWithPath:to] setResourceValue:@YES forKey:NSURLIsExcludedFromBackupKey error:nil];
        return nil;
    }
    [files removeItemAtPath:to error:nil];
    return unreadable ? unreadable.localizedDescription : @(error);
}
