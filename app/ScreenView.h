#import <UIKit/UIKit.h>
// Android's screen: a Metal layer that the runtime draws on, and its touches and keys.
@interface ScreenView : UIView
@property (nonatomic, readonly) CGSize pixels;
@end
uint64_t monotonic(NSTimeInterval uptime);     // UIKit's time stamps in the clock that Android uses, in ns
void taps_init(void);
