#import <UIKit/UIKit.h>
#import "Audio.h"
#import "Certificate.h"
#import "ScreenViewController.h"

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@end
@implementation AppDelegate
- (UISceneConfiguration *)application:(UIApplication *)app configurationForConnectingSceneSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    return [UISceneConfiguration configurationWithName:@"Screen" sessionRole:session.role];
}
@end

@interface SceneDelegate : UIResponder <UIWindowSceneDelegate>
@property (nonatomic) UIWindow *window;
@end
@implementation SceneDelegate
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *) scene];
    self.window.rootViewController = ScreenViewController.shared;
    [self.window makeKeyAndVisible];
    if (options.URLContexts.count) [self scene:scene openURLContexts:options.URLContexts];
    if (options.shortcutItem) [self shortcut:options.shortcutItem];
}
- (void)windowScene:(UIWindowScene *)scene performActionForShortcutItem:(UIApplicationShortcutItem *)item completionHandler:(void (^)(BOOL))done {
    [self shortcut:item]; done(YES);
}
- (void)shortcut:(UIApplicationShortcutItem *)item {
    if ([item.type isEqual:@"system"]) [ScreenViewController.shared system]; else [ScreenViewController.shared choose];
}
- (void)sceneDidBecomeActive:(UIScene *)scene {
    [Certificate lookIn:NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject from:ScreenViewController.shared];
}
- (void)scene:(UIScene *)scene openURLContexts:(NSSet<UIOpenURLContext *> *)urls {
    for (UIOpenURLContext *c in urls) [ScreenViewController.shared open:c.URL];
}
- (void)sceneDidEnterBackground:(UIScene *)scene { ScreenViewController.shared.visible = NO; audio_pause(true); }
- (void)sceneWillEnterForeground:(UIScene *)scene { ScreenViewController.shared.visible = YES; audio_pause(false); }
@end

int main(int argc, char *argv[]) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(AppDelegate.class)); }
}
