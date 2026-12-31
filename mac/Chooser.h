#import <AppKit/AppKit.h>

// A nil Magisk choice leaves the system as installed.
typedef void (^StartSystem)(NSString *identifier, NSURL *image, BOOL reduced, BOOL desktop, NSNumber *magisk);

@interface Chooser : NSView
- (instancetype)initWithDirectory:(NSString *)directory start:(StartSystem)start;
- (void)run:(id)sender;
@end
