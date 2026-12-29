// The web pages of Android's apps, shown by iOS's WebKit behind Android's screen (android/web.h).
#include <stdbool.h>
#include <stdint.h>
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#import <AppKit/AppKit.h>
#define WEB_VIEW NSView
#else
#import <UIKit/UIKit.h>
#define WEB_VIEW UIView
#endif
// Pages go into the view, which is behind the screen and as large. Each app of Android has its own cookies
// and storage; a file has the list of which are whose. On the main thread.
void web_start(WEB_VIEW *behind, double scale, NSString *list);
void web_erase(NSString *list);            // all of that, with Android's data
bool web_at(double x, double y);           // does a touch at this pixel of the screen belong to a page?
bool web_tap(double x, double y);          // for tests: a click there, if it does
// For tests: the pages where they are, below a picture that is partly transparent. Not on the main thread.
void web_picture(uint32_t *bgra, unsigned width, unsigned height);
