#import <Foundation/Foundation.h>

// Called on a worker thread. A successful import leaves a complete, unmounted
// system at a new path. Only the caller decides when to switch systems.
extern NSString *const imageNameFile;
NSString *prepareSystem(NSString *root, void (*say)(NSString *), void (*progress)(double));
NSString *importSystem(NSURL *file, NSString *to, void (*progress)(double));
