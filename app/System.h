#import <UIKit/UIKit.h>
// Which Android there is: the one in the app or another image (app/Gsi.h), and its data.
@interface System : NSObject
@property (class, readonly) NSString *root, *webList;       // and whose the web data is that iOS keeps
@property (class, readonly) BOOL reducedResolution;
// Before Android starts: unpacks or updates it, and does what was asked for in the menu. Returns what went wrong.
+ (NSString *)prepare;
// Erase, install another image, go back. What needs Android to be off is done at the next start if it runs.
+ (void)menuFrom:(UIViewController *)controller running:(BOOL)running then:(void (^)(void))done;
@end
