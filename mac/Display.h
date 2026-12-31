#import <AppKit/AppKit.h>

@interface Display : NSView
// A phone, or in desktop mode a screen of this size in points with this many pixels in each.
- (instancetype)initWithSize:(NSSize)size reduced:(BOOL)reduced;
- (instancetype)initWithDesktop:(NSSize)size scale:(CGFloat)scale;
@property (readonly) unsigned desktopDPI;  // 0: a phone
- (void)startAtRate:(unsigned)hz webList:(NSString *)list;
- (void)releaseInput;
@end
void androidButton(int code);
