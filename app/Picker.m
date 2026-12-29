#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#import "Picker.h"

// The identifier in the signature, without the team in front.
static NSString *signed_identifier(void) {
    CFTypeRef (*create)(CFAllocatorRef) = dlsym(RTLD_DEFAULT, "SecTaskCreateFromSelf");
    CFTypeRef (*entitlement)(CFTypeRef, CFStringRef, CFErrorRef *) = dlsym(RTLD_DEFAULT, "SecTaskCopyValueForEntitlement");
    CFTypeRef task = create && entitlement ? create(NULL) : NULL;
    if (!task) return nil;
    id value = CFBridgingRelease(entitlement(task, CFSTR("application-identifier"), NULL));
    CFRelease(task);
    if (![value isKindOfClass:NSString.class]) return nil;
    const NSRange dot = [value rangeOfString:@"."];
    return dot.location == NSNotFound ? value : [value substringFromIndex:dot.location + 1];
}

// The picker is another process. It is told who asks, and gives access to who has that name in the signature.
static void name_as_signed(void) {
    NSString *name = signed_identifier();
    if (!name.length || [name hasSuffix:@"*"] || [name isEqual:NSBundle.mainBundle.bundleIdentifier]) return;
    dlopen("/System/Library/PrivateFrameworks/DocumentManagerCore.framework/DocumentManagerCore", RTLD_NOW);
    const SEL set = NSSelectorFromString(@"setHostIdentifier:");
    Method method = class_getInstanceMethod(NSClassFromString(@"DOCConfiguration"), set);
    fprintf(stderr, "PICKER: signed with another identifier; %s\n", method ? "corrected" : "cannot be corrected");
    if (!method) return;
    void (*original)(id, SEL, NSString *) = (void *) method_getImplementation(method);
    method_setImplementation(method, imp_implementationWithBlock(^(id self, NSString *ignored) {
        fprintf(stderr, "PICKER: asks under the signed name\n");
        original(self, set, name);
    }));
}

UIDocumentPickerViewController *file_picker(id<UIDocumentPickerDelegate> delegate) {
    static dispatch_once_t once; dispatch_once(&once, ^{ name_as_signed(); });
    UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:@[UTTypeItem] asCopy:YES];
    picker.delegate = delegate;
    picker.directoryURL = [NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory inDomains:NSUserDomainMask].firstObject;
    return picker;
}

void file_picker_done(NSURL *file) {
    NSString *path = file.URLByResolvingSymlinksInPath.path, *temporary = [NSURL fileURLWithPath:NSTemporaryDirectory()].URLByResolvingSymlinksInPath.path;
    if ([path hasPrefix:[temporary stringByAppendingString:@"/"]]) [NSFileManager.defaultManager removeItemAtPath:path error:nil];
}
