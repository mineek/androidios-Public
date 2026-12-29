#import <UIKit/UIKit.h>
@interface ScreenViewController : UIViewController
+ (ScreenViewController *)shared;
- (void)show:(NSString *)text progress:(double)done;    // while Android is not there yet; nil and -1 leave what is shown
- (void)system;                            // the menu of app/System.h, before Android starts if it did not yet
- (void)choose;                            // which file to open
- (void)open:(NSURL *)file;                // an APK, or a signing certificate
@property (nonatomic) BOOL visible;        // Metal may not draw in the background
@end
