#import <WebKit/WebKit.h>
#import <objc/runtime.h>
#include <mach/mach.h>
#import "Web.h"
#include "android/web.h"
#include "gpu/metal.h"

// file: and content: are Android's own; its app reads them for us.
static NSString *const FILES = @"android-file", *const CONTENT = @"android-content", *const CALL = @"android:";

static WEB_VIEW *behind;
static double scale;
static NSString *list;
static NSMutableDictionary<NSString *, NSString *> *stores;                       // a store for each user of Android
static NSMutableDictionary<NSNumber *, NSMutableDictionary<NSNumber *, id> *> *sessions;   // the pages, by session and view
static NSMutableDictionary<NSNumber *, void (^)(NSDictionary *)> *asked;          // what Android has not answered
static NSMutableDictionary<NSNumber *, WKWebView *> *windows;                     // opened by a page, for nobody yet
static int64_t numbers;

// In a world of its own, which pages do not see. Text comes from Android's keyboard, so a page's fields are
// told what is typed, and what they have is told.
static NSString *const helper = @"(()=>{"
    "const send=m=>webkit.messageHandlers.android.postMessage(m);"
    "const deep=()=>{let e=document.activeElement;while(e&&e.shadowRoot&&e.shadowRoot.activeElement)e=e.shadowRoot.activeElement;return e};"
    "const edits=e=>!!e&&(e.isContentEditable||((e.tagName=='TEXTAREA'||e.tagName=='INPUT'&&!/^(button|submit|reset|checkbox|radio|file|image|range|color|hidden|date|time|datetime-local|month|week)$/.test(e.type))&&!e.readOnly&&!e.disabled));"
    "let now=null,last='';"
    "const tell=(what)=>{const e=deep();if(!edits(e)){if(now){now=null;last='';send({event:'blur'})}return}"
      "let t=e.isContentEditable?'':e.value||'',a=t.length,b=t.length;try{if(e.selectionStart!=null){a=e.selectionStart;b=e.selectionEnd}}catch(x){}"
      "if(e.type=='password')t='\\u2022'.repeat(t.length);if(t.length>4000){t='';a=b=0}"
      "const m={event:e===now&&!what?'text':'focus',type:e.isContentEditable?'text':e.tagName=='TEXTAREA'?'textarea':e.type,mode:e.inputMode||'',hint:e.enterKeyHint||'',form:!!e.form,text:t,start:a,end:b};"
      "const s=JSON.stringify(m);if(s==last&&!what)return;last=s;now=e;send(m)};"
    "addEventListener('focusin',()=>tell(1),true);addEventListener('focusout',()=>setTimeout(tell,0),true);"
    "addEventListener('input',()=>tell(),true);document.addEventListener('selectionchange',()=>{if(now)tell()});"
    "addEventListener('resize',()=>{const e=deep();if(edits(e))e.scrollIntoViewIfNeeded()});"        // the keyboard came
    "addEventListener('click',()=>{if(now&&deep()===now)tell(1)},true);"
    "const key=(e,type,k,c)=>e.dispatchEvent(new KeyboardEvent(type,{key:k,code:k=='Enter'||k=='Backspace'||k=='Tab'?k:'',keyCode:c,which:c,bubbles:true,cancelable:true,composed:true}));"
    "globalThis.__type=(n,s)=>{const e=deep();if(!edits(e))return;const k=n&&!s?'Backspace':'Unidentified',c=n&&!s?8:229;if(!key(e,'keydown',k,c)&&k=='Backspace')return;"
      "for(;n>0;n--)document.execCommand('delete');if(s)document.execCommand('insertText',false,s);key(e,'keyup',k,c);tell()};"
    "globalThis.__enter=()=>{const e=deep();if(!e)return;const go=key(e,'keydown','Enter',13)&&key(e,'keypress','Enter',13);"
      "if(go){if(e.isContentEditable||e.tagName=='TEXTAREA')document.execCommand('insertText',false,'\\n');"
      "else if(e.form){const b=e.form.querySelector('[type=submit],button:not([type])');if(b)b.click();else e.form.requestSubmit()}}key(e,'keyup','Enter',13)};"
    "globalThis.__leave=()=>{const e=deep();if(e&&edits(e))e.blur()};"
    "globalThis.__tap=(x,y)=>{let e=document.elementFromPoint(x,y);while(e&&e.shadowRoot){const i=e.shadowRoot.elementFromPoint(x,y);if(!i||i===e)break;e=i}if(!e)return'';"
      "const f=e.closest('a,button,input,textarea,select,label,[tabindex]')||e;for(const t of['pointerdown','mousedown','pointerup','mouseup'])e.dispatchEvent(new(t[0]=='p'?PointerEvent:MouseEvent)(t,{bubbles:true,cancelable:true,composed:true,view:window,clientX:x,clientY:y,button:0,detail:1}));"
      "f.focus&&f.focus();e.click();return e.outerHTML.slice(0,200)};"
    "if(window===top){let h=0;const size=()=>{const d=document.documentElement,n=d?Math.max(d.offsetHeight,document.body?document.body.scrollHeight:0):0;if(n!=h){h=n;send({event:'height',height:n})}};"
      "addEventListener('load',size);document.addEventListener('DOMContentLoaded',()=>{size();new ResizeObserver(size).observe(document.documentElement)});"
      "let t=0;addEventListener('scroll',()=>{if(!t)t=requestAnimationFrame(()=>{t=0;send({event:'scroll',x:scrollX,y:scrollY})})},{passive:true})}"
    "})()";
// Android's fonts of the page's console, for WebChromeClient.onConsoleMessage().
static NSString *const console_script = @"(()=>{const h=webkit.messageHandlers.androidconsole;for(const l of['log','info','warn','error','debug']){const f=console[l];"
    "console[l]=function(...a){try{h.postMessage([l,a.map(v=>typeof v=='string'?v:v instanceof Error?String(v):(()=>{try{return JSON.stringify(v)}catch(e){return String(v)}})()).join(' ').slice(0,4000)])}catch(e){}return f.apply(console,a)}}"
    "addEventListener('error',e=>{try{h.postMessage(['error',String(e.message),String(e.filename||''),e.lineno|0])}catch(x){}})})()";

static NSData *json(id value) { return [NSJSONSerialization dataWithJSONObject:value options:NSJSONWritingFragmentsAllowed error:nil]; }
static void tell(uint32_t session, NSDictionary *message) {
    NSData *d = json(message);
    if (d) web_send(session, d.bytes, d.length);
}
static NSString *quoted(NSString *text) { return [[NSString alloc] initWithData:json(text ?: @"") encoding:NSUTF8StringEncoding]; }

// A page's address as Android knows it, and as WebKit does.
static NSURL *inside(NSString *url) {
    if (!url.length) return nil;
    for (NSString *kind in @[@"file", @"content"]) {
        NSString *start = [kind stringByAppendingString:@"://"];
        if (url.length > start.length && [url compare:start options:NSCaseInsensitiveSearch range:NSMakeRange(0, start.length)] == NSOrderedSame)
            url = [NSString stringWithFormat:@"%@://%@%@", [kind isEqual:@"file"] ? FILES : CONTENT, [kind isEqual:@"file"] ? @"local" : @"", [url substringFromIndex:start.length]];
    }
    return [NSURL URLWithString:url];      // encodes what has to be
}
static NSString *outside(NSURL *url) {
    NSString *s = url.absoluteString ?: @"about:blank", *file = [FILES stringByAppendingString:@"://local"], *content = [CONTENT stringByAppendingString:@"://"];
    if ([s hasPrefix:file]) return [@"file://" stringByAppendingString:[s substringFromIndex:file.length]];
    if ([s hasPrefix:content]) return [@"content://" stringByAppendingString:[s substringFromIndex:content.length]];
    return s;
}

static WKWebsiteDataStore *store_of(uint32_t uid) {
    static NSMutableDictionary<NSString *, WKWebsiteDataStore *> *open;
    if (!open) open = [NSMutableDictionary new];
    NSString *user = [NSString stringWithFormat:@"%u", uid];
    if (!open[user]) {
        if (!stores[user]) { stores[user] = NSUUID.UUID.UUIDString; [stores writeToFile:list atomically:YES]; }
        open[user] = [WKWebsiteDataStore dataStoreForIdentifier:[[NSUUID alloc] initWithUUIDString:stores[user]]];
    }
    return open[user];
}

// ---- one page ----------------------------------------------------------------

@interface Page : NSObject <WKNavigationDelegate, WKUIDelegate, WKScriptMessageHandler, WKURLSchemeHandler>
@property (nonatomic) WKWebView *web;
@property (nonatomic) CGRect place;        // pixels of the screen; empty if it is not visible
@property (nonatomic) CGRect touchable;    // where the system's own bars and gestures are not
@property (nonatomic) CGSize size;         // pixels, that Android gives it
@end

// WebKit keeps its handlers, and they their page.
@interface Weak : NSObject <WKScriptMessageHandler>
@end
@implementation Weak { __weak Page *_page; }
- (instancetype)initWith:(Page *)page { if ((self = [super init])) _page = page; return self; }
- (void)userContentController:(WKUserContentController *)c didReceiveScriptMessage:(WKScriptMessage *)m { [_page userContentController:c didReceiveScriptMessage:m]; }
@end

@implementation Page {
    uint32_t _session, _uid;
    NSNumber *_view;
    BOOL _private, _loading, _ownLoad, _windows, _closed, _failed;
    NSMutableDictionary<NSString *, NSArray<NSString *> *> *_interfaces;
    NSString *_at;                         // the page that is there, not the one that is on its way
    WKFrameInfo *_typing;                  // the frame whose field has the focus
    NSMutableSet *_tasks;
}

- (instancetype)initIn:(uint32_t)session of:(uint32_t)uid view:(NSNumber *)view with:(NSDictionary *)m {
    if ((self = [super init])) {
        _session = session; _uid = uid; _view = view; _private = [m[@"private"] boolValue];
        _interfaces = [NSMutableDictionary new]; _tasks = [NSMutableSet new];
        WKWebViewConfiguration *c = [WKWebViewConfiguration new];
        c.websiteDataStore = _private ? WKWebsiteDataStore.nonPersistentDataStore : store_of(uid);
        [c setURLSchemeHandler:self forURLScheme:FILES];
        [c setURLSchemeHandler:self forURLScheme:CONTENT];
        c.mediaTypesRequiringUserActionForPlayback = [m[@"gesture"] boolValue] ? WKAudiovisualMediaTypeAll : WKAudiovisualMediaTypeNone;
        c.preferences.javaScriptCanOpenWindowsAutomatically = YES;
        c.defaultWebpagePreferences.preferredContentMode = WKContentModeMobile;
#if !TARGET_OS_OSX
        c.allowsInlineMediaPlayback = YES;
        c.dataDetectorTypes = WKDataDetectorTypeNone;
#endif
        [self use:[[WKWebView alloc] initWithFrame:CGRectMake(0, 0, 100, 100) configuration:c]];
    }
    return self;
}
- (void)use:(WKWebView *)web {
    [self drop];
    _web = web;
    web.navigationDelegate = self; web.UIDelegate = self;
    for (NSString *key in @[@"estimatedProgress", @"title", @"URL"]) [web addObserver:self forKeyPath:key options:0 context:NULL];
#if !TARGET_OS_OSX
    web.allowsLinkPreview = NO;
    web.scrollView.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
    if (@available(iOS 16.4, *)) web.inspectable = getenv("LX_TAPS") != NULL;
    [self quiet];
#endif
    [self scripts];
    [self arrange];
#if TARGET_OS_OSX
    [behind addSubview:web positioned:NSWindowBelow relativeTo:nil];
#else
    [behind insertSubview:web atIndex:0];
#endif
}
- (void)drop {
    if (!_web) return;
    for (NSString *key in @[@"estimatedProgress", @"title", @"URL"]) [_web removeObserver:self forKeyPath:key];
    _web.navigationDelegate = nil; _web.UIDelegate = nil;
    [_web.configuration.userContentController removeAllScriptMessageHandlers];
    [_web stopLoading];
    [_web removeFromSuperview];
    _web = nil;
}
- (void)close { _closed = YES; [self drop]; }

#if !TARGET_OS_OSX
// Android's keyboard is the one that types, so iOS's stays away.
static id no_view(id self, SEL _cmd) { return nil; }
static id empty_view(id self, SEL _cmd) {
    static UIView *empty; static dispatch_once_t once;
    dispatch_once(&once, ^{ empty = [[UIView alloc] initWithFrame:CGRectZero]; });
    return empty;
}
- (void)quiet {
    for (UIView *v in _web.scrollView.subviews) {
        if (![NSStringFromClass(v.class) hasPrefix:@"WKContent"]) continue;
        static Class quiet; static dispatch_once_t once;
        dispatch_once(&once, ^{
            quiet = objc_allocateClassPair(v.class, "WKContentWithoutKeyboard", 0);
            class_addMethod(quiet, @selector(inputView), (IMP) empty_view, "@@:");
            class_addMethod(quiet, @selector(inputAccessoryView), (IMP) no_view, "@@:");
            objc_registerClassPair(quiet);
        });
        object_setClass(v, quiet);
    }
}
#endif

// What an app offers to its pages. They wait for the answer, as nothing but a dialog lets them.
- (void)scripts {
    WKUserContentController *c = _web.configuration.userContentController;
    [c removeAllUserScripts]; [c removeAllScriptMessageHandlers];
    WKContentWorld *own = WKContentWorld.defaultClientWorld, *page = WKContentWorld.pageWorld;
    Weak *weak = [[Weak alloc] initWith:self];
    [c addScriptMessageHandler:weak contentWorld:own name:@"android"];
    [c addScriptMessageHandler:weak contentWorld:page name:@"androidconsole"];
    [c addUserScript:[[WKUserScript alloc] initWithSource:helper injectionTime:WKUserScriptInjectionTimeAtDocumentStart forMainFrameOnly:NO inContentWorld:own]];
    NSMutableString *s = [console_script mutableCopy];
    for (NSString *name in _interfaces)
        [s appendFormat:@";(()=>{const p=window.prompt.bind(window),n=%@,o={};for(const m of %@)o[m]=function(...a){"
            "const r=JSON.parse(p('%@',JSON.stringify([n,m,a.map(v=>v===undefined?null:v)]))||'{}');if(r.error)throw new Error(r.error);return r.value};window[n]=o})()",
            quoted(name), [[NSString alloc] initWithData:json(_interfaces[name]) encoding:NSUTF8StringEncoding], CALL];
    [c addUserScript:[[WKUserScript alloc] initWithSource:s injectionTime:WKUserScriptInjectionTimeAtDocumentStart forMainFrameOnly:NO inContentWorld:page]];
}

- (void)setPlace:(CGRect)place { _place = place; [self arrange]; }
- (void)arrange {
    if (!_web) return;
    const CGSize size = _size.width >= 1 && _size.height >= 1 ? _size : CGSizeMake(320 * scale, 480 * scale);
    const CGRect f = {{_place.origin.x / scale, _place.origin.y / scale}, {size.width / scale, size.height / scale}};
    if (isfinite(f.origin.x) && isfinite(f.origin.y) && !CGRectEqualToRect(_web.frame, f)) _web.frame = f;
}

// ---- to Android

- (void)tell:(NSDictionary *)message {
    if (_closed) return;
    NSMutableDictionary *m = [message mutableCopy];
    m[@"view"] = _view;
    tell(_session, m);
}
- (void)ask:(NSDictionary *)message then:(void (^)(NSDictionary *))answer {
    if (_closed) { answer(@{}); return; }
    NSMutableDictionary *m = [message mutableCopy];
    m[@"call"] = @(++numbers); m[@"view"] = _view;
    asked[m[@"call"]] = answer;
    tell(_session, m);
}
- (void)state:(NSString *)event more:(NSDictionary *)more {
    NSMutableDictionary *m = [NSMutableDictionary dictionaryWithDictionary:more ?: @{}];
    WKBackForwardList *all = _web.backForwardList;
    NSMutableArray *items = [NSMutableArray new];
    void (^add)(WKBackForwardListItem *) = ^(WKBackForwardListItem *i) { [items addObject:@[outside(i.URL), outside(i.initialURL), i.title ?: @""]]; };
    for (WKBackForwardListItem *i in all.backList) add(i);
    if (all.currentItem) add(all.currentItem);
    for (WKBackForwardListItem *i in all.forwardList) add(i);
    m[@"event"] = event; m[@"history"] = items; m[@"index"] = @(all.currentItem ? (NSInteger) all.backList.count : -1);
    if (!m[@"url"]) m[@"url"] = _at ?: outside(_web.URL);
    if (!m[@"title"]) m[@"title"] = _web.title ?: @"";
    [self tell:m];
}
- (void)observeValueForKeyPath:(NSString *)key ofObject:(id)o change:(NSDictionary *)change context:(void *)context {
    if ([key isEqual:@"estimatedProgress"]) [self tell:@{@"event": @"progress", @"progress": @((int) (_web.estimatedProgress * 100))}];
    else if ([key isEqual:@"title"]) [self state:@"title" more:nil];
    else if (!_loading && _web.URL) { _at = outside(_web.URL); [self state:@"visited" more:nil]; }          // a page that changes its own address
}

- (void)userContentController:(WKUserContentController *)c didReceiveScriptMessage:(WKScriptMessage *)message {
    if ([message.name isEqual:@"androidconsole"]) {
        NSArray *a = message.body;
        if (![a isKindOfClass:NSArray.class] || a.count < 2) return;
        [self tell:@{@"event": @"console", @"level": [a[0] description], @"text": [a[1] description], @"source": a.count > 3 ? [a[2] description] : outside(message.frameInfo.request.URL), @"line": a.count > 3 ? a[3] : @0}];
        return;
    }
    NSMutableDictionary *m = [message.body isKindOfClass:NSDictionary.class] ? [message.body mutableCopy] : nil;
    if (!m) return;
    if ([m[@"event"] isEqual:@"focus"]) _typing = message.frameInfo;
    if ([m[@"event"] isEqual:@"height"]) m[@"height"] = @([m[@"height"] doubleValue] * scale);
    if ([m[@"event"] isEqual:@"scroll"]) { m[@"x"] = @([m[@"x"] doubleValue] * scale); m[@"y"] = @([m[@"y"] doubleValue] * scale); }
    [self tell:m];
}

// ---- going places

- (void)webView:(WKWebView *)web decidePolicyForNavigationAction:(WKNavigationAction *)action decisionHandler:(void (^)(WKNavigationActionPolicy))decide {
    // One more than WebKit documents: iOS does not get to open its own app for the address.
    const WKNavigationActionPolicy allow = (WKNavigationActionPolicy) (WKNavigationActionPolicyAllow + 2);
    NSURL *url = action.request.URL;
    NSString *kind = url.scheme.lowercaseString ?: @"";
    const BOOL main = !action.targetFrame || action.targetFrame.mainFrame, known = [@[@"http", @"https", @"about", @"data", @"blob", @"javascript", FILES, CONTENT] containsObject:kind];
    const BOOL own = main && (_ownLoad || _failed);
    if (main) _ownLoad = NO;
    if (!action.targetFrame) { decide(allow); return; }          // a new window: see below
    const BOOL ask = known ? main && !own && ![action.request.HTTPMethod isEqual:@"POST"] && action.navigationType != WKNavigationTypeReload && action.navigationType != WKNavigationTypeBackForward &&
        ![kind isEqual:@"about"] : YES;
    if (!ask) { decide(allow); return; }
    [self ask:@{@"event": @"override", @"url": outside(url), @"main": @(main), @"redirect": @(_loading), @"gesture": @((BOOL) (action.navigationType == WKNavigationTypeLinkActivated)),
            @"method": action.request.HTTPMethod ?: @"GET", @"headers": action.request.allHTTPHeaderFields ?: @{}} then:^(NSDictionary *a) {
        const BOOL taken = [a[@"value"] boolValue];
        decide(taken || !known ? WKNavigationActionPolicyCancel : allow);
        if (!taken && !known && main && !self->_closed) [self tell:@{@"event": @"fail", @"url": outside(url), @"code": @-10, @"text": @"net::ERR_UNKNOWN_URL_SCHEME", @"main": @YES, @"stays": @YES}];
    }];
}
- (void)webView:(WKWebView *)web decidePolicyForNavigationResponse:(WKNavigationResponse *)r decisionHandler:(void (^)(WKNavigationResponsePolicy))decide {
    NSHTTPURLResponse *h = [r.response isKindOfClass:NSHTTPURLResponse.class] ? (id) r.response : nil;
    NSString *how = [h valueForHTTPHeaderField:@"Content-Disposition"] ?: @"";
    if (!r.canShowMIMEType || [how.lowercaseString hasPrefix:@"attachment"]) {
        [self tell:@{@"event": @"download", @"url": outside(r.response.URL), @"disposition": how, @"type": r.response.MIMEType ?: @"", @"size": @(r.response.expectedContentLength)}];
        decide(WKNavigationResponsePolicyCancel);
        return;
    }
    if (h.statusCode >= 400) [self tell:@{@"event": @"http", @"url": outside(h.URL), @"status": @(h.statusCode), @"type": h.MIMEType ?: @"", @"main": @(r.forMainFrame), @"headers": h.allHeaderFields}];
    decide(WKNavigationResponsePolicyAllow);
}
- (void)webView:(WKWebView *)web didStartProvisionalNavigation:(WKNavigation *)n { _loading = YES; }
// Where the page was that failed there is a word about it, as in Chromium: with a place in the history, and that can be tried again.
- (void)explain:(NSURL *)url text:(NSString *)text {
    if (!url || [url.scheme isEqual:@"about"]) return;
    _failed = YES;
    [_web loadSimulatedRequest:[NSURLRequest requestWithURL:url] responseHTMLString:[NSString stringWithFormat:
        @"<!doctype html><meta name=viewport content='width=device-width'><meta name=color-scheme content='light dark'><title>Webpage not available</title>"
        "<body style='font:16px sans-serif;margin:24px'><h2>Webpage not available</h2><p style='word-break:break-all' id=u></p><p>%@</p><script>u.textContent=location.href</script>", text]];
}
- (void)webView:(WKWebView *)web didCommitNavigation:(WKNavigation *)n {
    _typing = nil; _at = outside(web.URL);
    [self tell:@{@"event": @"blur"}];
    [self state:_failed ? @"history" : @"start" more:nil];
}
- (void)webView:(WKWebView *)web didFinishNavigation:(WKNavigation *)n {
    _loading = NO;
    if (_failed) { _failed = NO; return; }                       // this was told
    // The title comes a little later than this, but apps ask for it now.
    NSString *at = _at;
    [web evaluateJavaScript:@"document.title" inFrame:nil inContentWorld:WKContentWorld.defaultClientWorld completionHandler:^(id title, NSError *e) {
        [self state:@"finish" more:@{@"url": at ?: @"about:blank", @"title": [title isKindOfClass:NSString.class] ? title : @""}];
    }];
}
- (void)failed:(NSError *)e {
    _loading = NO;
    // 102: it became a download, or the app takes care of it
    if ((e.code == NSURLErrorCancelled && [e.domain isEqual:NSURLErrorDomain]) || ([e.domain isEqual:@"WebKitErrorDomain"] && (e.code == 102 || e.code == 204))) return;
    int code = -1; NSString *text = @"net::ERR_FAILED";
    if ([e.domain isEqual:NSURLErrorDomain]) switch (e.code) {
        case NSURLErrorNotConnectedToInternet: case NSURLErrorDataNotAllowed: code = -2; text = @"net::ERR_INTERNET_DISCONNECTED"; break;
        case NSURLErrorCannotFindHost: case NSURLErrorDNSLookupFailed: code = -2; text = @"net::ERR_NAME_NOT_RESOLVED"; break;
        case NSURLErrorCannotConnectToHost: code = -6; text = @"net::ERR_CONNECTION_REFUSED"; break;
        case NSURLErrorNetworkConnectionLost: code = -6; text = @"net::ERR_CONNECTION_RESET"; break;
        case NSURLErrorTimedOut: code = -8; text = @"net::ERR_TIMED_OUT"; break;
        case NSURLErrorHTTPTooManyRedirects: code = -9; text = @"net::ERR_TOO_MANY_REDIRECTS"; break;
        case NSURLErrorFileDoesNotExist: code = -14; text = @"net::ERR_FILE_NOT_FOUND"; break;
        default: if (e.code <= NSURLErrorSecureConnectionFailed && e.code >= NSURLErrorClientCertificateRequired) { code = -11; text = @"net::ERR_CERT_INVALID"; }
    }
    NSURL *url = e.userInfo[NSURLErrorFailingURLErrorKey];
    [self state:@"fail" more:@{@"url": url ? outside(url) : outside(_web.URL), @"code": @(code), @"text": text, @"main": @YES}];
    if (!_failed) [self explain:url text:text]; else _failed = NO;
}
- (void)webView:(WKWebView *)web didFailProvisionalNavigation:(WKNavigation *)n withError:(NSError *)e { [self failed:e]; }
- (void)webView:(WKWebView *)web didFailNavigation:(WKNavigation *)n withError:(NSError *)e { [self failed:e]; }
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)web { [web reload]; }      // iOS needed its memory

- (WKWebView *)webView:(WKWebView *)web createWebViewWithConfiguration:(WKWebViewConfiguration *)c forNavigationAction:(WKNavigationAction *)action windowFeatures:(WKWindowFeatures *)f {
    if (!_windows) {
        [web loadRequest:action.request];
        return nil;
    }
    c.userContentController = [WKUserContentController new];
    WKWebView *popup = [[WKWebView alloc] initWithFrame:web.frame configuration:c];
    NSNumber *n = @(++numbers);
    windows[n] = popup;
    [self ask:@{@"event": @"window", @"window": n, @"url": outside(action.request.URL), @"gesture": @((BOOL) (action.navigationType == WKNavigationTypeLinkActivated))} then:^(NSDictionary *a) { if (![a[@"value"] boolValue]) [windows removeObjectForKey:n]; }];
    return popup;
}
- (void)webViewDidClose:(WKWebView *)web { [self tell:@{@"event": @"close"}]; }

// ---- dialogs, and calls of what the app offers

- (void)dialog:(NSString *)kind text:(NSString *)text value:(NSString *)value of:(WKFrameInfo *)frame then:(void (^)(NSDictionary *))then {
    [self ask:@{@"event": @"dialog", @"kind": kind, @"text": text ?: @"", @"value": value ?: @"", @"url": outside(frame.request.URL)} then:then];
}
- (void)webView:(WKWebView *)web runJavaScriptAlertPanelWithMessage:(NSString *)text initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(void))done {
    [self dialog:@"alert" text:text value:nil of:frame then:^(NSDictionary *a) { done(); }];
}
- (void)webView:(WKWebView *)web runJavaScriptConfirmPanelWithMessage:(NSString *)text initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(BOOL))done {
    [self dialog:@"confirm" text:text value:nil of:frame then:^(NSDictionary *a) { done([a[@"ok"] boolValue]); }];
}
- (void)webView:(WKWebView *)web runJavaScriptTextInputPanelWithPrompt:(NSString *)text defaultText:(NSString *)value initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(NSString *))done {
    if ([text isEqual:CALL]) {
        [self ask:@{@"event": @"interface", @"what": value ?: @"[]"} then:^(NSDictionary *a) { done(a[@"value"] ?: @"{}"); }];
        return;
    }
    [self dialog:@"prompt" text:text value:value of:frame then:^(NSDictionary *a) { done([a[@"ok"] boolValue] ? a[@"value"] ?: @"" : nil); }];
}
- (void)webView:(WKWebView *)web requestMediaCapturePermissionForOrigin:(WKSecurityOrigin *)origin initiatedByFrame:(WKFrameInfo *)frame type:(WKMediaCaptureType)type decisionHandler:(void (^)(WKPermissionDecision))decide {
    decide(WKPermissionDecisionDeny);
}
- (void)webView:(WKWebView *)web runOpenPanelWithParameters:(WKOpenPanelParameters *)p initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(NSArray<NSURL *> *))done {
    [self ask:@{@"event": @"files", @"many": @(p.allowsMultipleSelection)} then:^(NSDictionary *a) {
        NSMutableArray *urls = [NSMutableArray new];
        for (NSDictionary *file in a[@"files"]) {
            NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString], *name = [[file[@"name"] description] lastPathComponent];
            NSData *data = [[NSData alloc] initWithBase64EncodedString:file[@"data"] ?: @"" options:0];
            [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
            NSString *path = [dir stringByAppendingPathComponent:name.length ? name : @"file"];
            if ([data writeToFile:path atomically:YES]) [urls addObject:[NSURL fileURLWithPath:path]];
        }
        done(urls.count ? urls : nil);
    }];
}

// ---- file: and content:

- (void)webView:(WKWebView *)web startURLSchemeTask:(id<WKURLSchemeTask>)task {
    [_tasks addObject:task];
    NSURL *url = task.request.URL;
    [self ask:@{@"event": @"resource", @"url": outside(url)} then:^(NSDictionary *a) {
        if (![self->_tasks containsObject:task]) return;
        [self->_tasks removeObject:task];
        NSData *data = a[@"data"] ? [[NSData alloc] initWithBase64EncodedString:a[@"data"] options:0] : nil;
        if (!data) { [task didFailWithError:[NSError errorWithDomain:NSURLErrorDomain code:NSURLErrorFileDoesNotExist userInfo:@{NSURLErrorFailingURLErrorKey: url}]]; return; }
        NSString *type = a[@"type"] ?: @"application/octet-stream";
        if ([type hasPrefix:@"text/"] && ![type containsString:@"charset"]) type = [type stringByAppendingString:@"; charset=utf-8"];
        [task didReceiveResponse:[[NSHTTPURLResponse alloc] initWithURL:url statusCode:200 HTTPVersion:@"HTTP/1.1"
            headerFields:@{@"Content-Type": type, @"Content-Length": [NSString stringWithFormat:@"%lu", (unsigned long) data.length], @"Access-Control-Allow-Origin": @"*"}]];
        [task didReceiveData:data];
        [task didFinish];
    }];
}
- (void)webView:(WKWebView *)web stopURLSchemeTask:(id<WKURLSchemeTask>)task { [_tasks removeObject:task]; }

// ---- what Android wants

- (void)run:(NSString *)script { [_web evaluateJavaScript:script inFrame:_typing inContentWorld:WKContentWorld.defaultClientWorld completionHandler:nil]; }

- (void)do:(NSString *)what with:(NSDictionary *)m {
    if ([what isEqual:@"load"] || [what isEqual:@"post"]) {
        NSURL *url = inside(m[@"url"]);
        if (!url) { [self tell:@{@"event": @"fail", @"url": m[@"url"] ?: @"", @"code": @-12, @"text": @"net::ERR_INVALID_URL", @"main": @YES}]; return; }
        NSMutableURLRequest *r = [NSMutableURLRequest requestWithURL:url];
        for (NSString *name in m[@"headers"]) [r setValue:[m[@"headers"][name] description] forHTTPHeaderField:name];
        if ([what isEqual:@"post"]) {
            r.HTTPMethod = @"POST"; r.HTTPBody = [[NSData alloc] initWithBase64EncodedString:m[@"body"] ?: @"" options:0];
            if (![r valueForHTTPHeaderField:@"Content-Type"]) [r setValue:@"application/x-www-form-urlencoded" forHTTPHeaderField:@"Content-Type"];
        }
        if ([m[@"cache"] intValue] == 2) r.cachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
        if ([m[@"cache"] intValue] == 1) r.cachePolicy = NSURLRequestReturnCacheDataElseLoad;
        _ownLoad = YES;
        [_web loadRequest:r];
    } else if ([what isEqual:@"data"]) {
        NSData *data = [[NSData alloc] initWithBase64EncodedString:m[@"data"] ?: @"" options:0];
        NSURL *base = inside(m[@"base"]) ?: [NSURL URLWithString:@"about:blank"];
        _ownLoad = YES;
        [_web loadData:data MIMEType:m[@"type"] characterEncodingName:@"utf-8" baseURL:base];
    } else if ([what isEqual:@"eval"]) {
        NSNumber *call = m[@"call"];
        const uint32_t session = _session;
        [_web evaluateJavaScript:m[@"script"] ?: @"" inFrame:nil inContentWorld:WKContentWorld.pageWorld completionHandler:^(id v, NSError *e) {
            if (!call) return;
            const BOOL fits = v && [NSJSONSerialization isValidJSONObject:@[v]];
            tell(session, @{@"answer": call, @"value": fits ? [[NSString alloc] initWithData:json(v) encoding:NSUTF8StringEncoding] : @"null"});
        }];
    } else if ([what isEqual:@"size"]) { _size = CGSizeMake([m[@"width"] doubleValue], [m[@"height"] doubleValue]); [self arrange]; }
    else if ([what isEqual:@"touchable"]) _touchable = CGRectMake([m[@"left"] doubleValue], [m[@"top"] doubleValue], [m[@"right"] doubleValue] - [m[@"left"] doubleValue], [m[@"bottom"] doubleValue] - [m[@"top"] doubleValue]);
    else if ([what isEqual:@"settings"]) {
        if (m[@"agent"]) _web.customUserAgent = m[@"agent"];
        if (m[@"script"]) _web.configuration.defaultWebpagePreferences.allowsContentJavaScript = [m[@"script"] boolValue];
        if (m[@"windows"]) _windows = [m[@"windows"] boolValue];
#if !TARGET_OS_OSX
        if (m[@"zoom"]) _web.scrollView.pinchGestureRecognizer.enabled = [m[@"zoom"] boolValue];
#endif
        if (m[@"text"]) [_web setValue:@([m[@"text"] doubleValue] / 100) forKey:@"pageZoom"];
    } else if ([what isEqual:@"interface"]) { _interfaces[m[@"name"]] = m[@"methods"]; [self scripts]; }
    else if ([what isEqual:@"uninterface"]) { [_interfaces removeObjectForKey:m[@"name"]]; [self scripts]; }
    else if ([what isEqual:@"type"]) [self run:[NSString stringWithFormat:@"__type(%d,%@)", [m[@"delete"] intValue], quoted(m[@"text"])]];
    else if ([what isEqual:@"enter"]) [self run:@"__enter()"];
    else if ([what isEqual:@"leave"]) [self run:@"__leave()"];
    else if ([what isEqual:@"color"]) {
        const uint32_t c = [m[@"color"] unsignedIntValue];
        const double a = (c >> 24) / 255., r = (c >> 16 & 255) / 255., g = (c >> 8 & 255) / 255., b = (c & 255) / 255.;
#if TARGET_OS_OSX
        _web.underPageBackgroundColor = [NSColor colorWithSRGBRed:r green:g blue:b alpha:a];
#else
        UIColor *color = [UIColor colorWithRed:r green:g blue:b alpha:a];
        _web.opaque = a >= 1; _web.backgroundColor = color; _web.scrollView.backgroundColor = color; _web.underPageBackgroundColor = color;
#endif
    } else if ([what isEqual:@"go"]) {
        WKBackForwardListItem *i = [_web.backForwardList itemAtIndex:[m[@"steps"] integerValue]];
        if (i) [_web goToBackForwardListItem:i];
    } else if ([what isEqual:@"refuse"]) [windows removeObjectForKey:m[@"window"]];
    else if ([what isEqual:@"stop"]) [_web stopLoading];
    else if ([what isEqual:@"reload"]) [_web reload];
    else if ([what isEqual:@"pause"]) [_web setAllMediaPlaybackSuspended:[m[@"value"] boolValue] completionHandler:nil];
    else if ([what isEqual:@"adopt"]) { WKWebView *w = windows[m[@"window"]]; if (w) { [windows removeObjectForKey:m[@"window"]]; [self use:w]; } }
}
@end

// ---- all pages --------------------------------------------------------------------

static void cookies(uint32_t session, uint32_t uid, NSString *what, NSDictionary *m) {
    WKHTTPCookieStore *jar = store_of(uid).httpCookieStore;
    NSNumber *call = m[@"call"] ?: @0;
    void (^answer)(id) = ^(id value) { tell(session, @{@"answer": call, @"value": value}); };
    if ([what isEqual:@"setcookie"]) {
        NSURL *url = [NSURL URLWithString:m[@"url"] ?: @""];
        NSHTTPCookie *c = url ? [NSHTTPCookie cookiesWithResponseHeaderFields:@{@"Set-Cookie": m[@"value"] ?: @""} forURL:url].firstObject : nil;
        if (c) [jar setCookie:c completionHandler:^{ answer(@YES); }]; else answer(@NO);
        return;
    }
    [jar getAllCookies:^(NSArray<NSHTTPCookie *> *all) {
        if ([what isEqual:@"cookies"]) {
            NSURL *url = [NSURL URLWithString:m[@"url"] ?: @""];
            NSString *host = url.host.lowercaseString ?: @"", *path = url.path.length ? url.path : @"/";
            NSMutableArray *out = [NSMutableArray new];
            for (NSHTTPCookie *c in all) {
                NSString *d = c.domain.lowercaseString, *p = c.path.length ? c.path : @"/";
                const BOOL here = [d hasPrefix:@"."] ? [host isEqual:[d substringFromIndex:1]] || [host hasSuffix:d] : [host isEqual:d];
                const BOOL under = [path isEqual:p] || ([path hasPrefix:p] && ([p hasSuffix:@"/"] || [path characterAtIndex:p.length] == '/'));
                if (here && under && (!c.secure || [url.scheme.lowercaseString isEqual:@"https"])) [out addObject:[NSString stringWithFormat:@"%@=%@", c.name, c.value]];
            }
            answer([out componentsJoinedByString:@"; "]);
            return;
        }
        if ([what isEqual:@"hascookies"]) { answer(@((BOOL) (all.count > 0))); return; }
        const BOOL sessionOnly = [what isEqual:@"dropsession"];
        dispatch_group_t g = dispatch_group_create();
        unsigned n = 0;
        for (NSHTTPCookie *c in all) if (!sessionOnly || c.sessionOnly) { n++; dispatch_group_enter(g); [jar deleteCookie:c completionHandler:^{ dispatch_group_leave(g); }]; }
        dispatch_group_notify(g, dispatch_get_main_queue(), ^{ answer(@((BOOL) (n > 0))); });
    }];
}

static uint64_t addresses(void) {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, (task_info_t) &info, &count) ? 0 : info.virtual_size;
}

static void received(uint32_t session, uint32_t uid, NSData *data) {
    NSDictionary *m = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![m isKindOfClass:NSDictionary.class]) return;
    if (m[@"answer"]) {
        void (^f)(NSDictionary *) = asked[m[@"answer"]];
        [asked removeObjectForKey:m[@"answer"]];
        if (f) f(m);
        return;
    }
    NSString *what = [m[@"do"] description] ?: @"";
    NSNumber *view = m[@"view"];
    if (!view) {
        if ([what isEqual:@"clear"]) {
            NSSet *types = [m[@"all"] boolValue] ? WKWebsiteDataStore.allWebsiteDataTypes : [NSSet setWithArray:@[WKWebsiteDataTypeDiskCache, WKWebsiteDataTypeMemoryCache]];
            if ([m[@"all"] boolValue]) { NSMutableSet *t = [types mutableCopy]; [t removeObject:WKWebsiteDataTypeCookies]; types = t; }
            [store_of(uid) removeDataOfTypes:types modifiedSince:NSDate.distantPast completionHandler:^{}];
        } else cookies(session, uid, what, m);
        return;
    }
    NSMutableDictionary *pages = sessions[@(session)];
    if ([what isEqual:@"new"]) {
        if (!pages) sessions[@(session)] = pages = [NSMutableDictionary new];
        static uint64_t before;
        const bool first = !before;
        if (first) before = addresses();
        pages[view] = [[Page alloc] initIn:session of:uid view:view with:m];
        if (first) dprintf(666, "WEB: the first page took %llu MB of addresses\n", (addresses() - before) >> 20);
    } else if ([what isEqual:@"destroy"]) { [(Page *) pages[view] close]; [pages removeObjectForKey:view]; }
    else [(Page *) pages[view] do:what with:m];
}
static void message(uint32_t session, uint32_t uid, const void *text, size_t size) {
    NSData *data = [NSData dataWithBytes:text length:size];
    dispatch_async(dispatch_get_main_queue(), ^{ received(session, uid, data); });
}
static void gone(uint32_t session) {
    dispatch_async(dispatch_get_main_queue(), ^{
        for (Page *p in [sessions[@(session)] allValues]) [p close];
        [sessions removeObjectForKey:@(session)];
    });
}

// Places come with every picture; only the newest matter.
static struct web_place latest[8];
static unsigned latest_count;
static bool latest_waits;
static pthread_mutex_t latest_lock = PTHREAD_MUTEX_INITIALIZER;
static void place(void) {
    struct web_place p[8];
    pthread_mutex_lock(&latest_lock);
    const unsigned n = latest_count;
    memcpy(p, latest, sizeof p);
    latest_waits = false;
    pthread_mutex_unlock(&latest_lock);
    NSMutableArray<Page *> *placed = [NSMutableArray new];
    for (unsigned i = 0; i < n; i++) {
        Page *page = sessions[@(p[i].session)][@(p[i].view)];
        const CGRect r = CGRectMake(p[i].frame[0], p[i].frame[1], p[i].frame[2] - p[i].frame[0], p[i].frame[3] - p[i].frame[1]);
        if (!page) continue;
        if (!CGRectEqualToRect(page.place, r)) page.place = r;
        [placed addObject:page];
    }
    static NSArray<Page *> *before;
    for (Page *page in before) if (![placed containsObject:page]) page.place = CGRectZero;
    if (![before isEqual:placed]) for (Page *page in placed) if (page.web) {          // in front of those that nobody sees
#if TARGET_OS_OSX
        [behind addSubview:page.web positioned:NSWindowAbove relativeTo:nil];
#else
        [behind bringSubviewToFront:page.web];
#endif
    }
#if !TARGET_OS_OSX
    if (before.count && !placed.count) [[behind.superview viewWithTag:1] becomeFirstResponder];      // the screen: keys are Android's again
#endif
    before = placed;
}
static void shown(const struct web_place *places, unsigned count) {
    pthread_mutex_lock(&latest_lock);
    memcpy(latest, places, count * sizeof *places); latest_count = count;
    const bool waits = latest_waits;
    latest_waits = true;
    pthread_mutex_unlock(&latest_lock);
    if (!waits) dispatch_async(dispatch_get_main_queue(), ^{ place(); });
}

static Page *page_at(double x, double y) {
    Page *found = nil;
    for (NSNumber *s in sessions) for (Page *p in sessions[s].allValues)
        if (CGRectContainsPoint(p.place, CGPointMake(x, y)) && (CGRectIsEmpty(p.touchable) || CGRectContainsPoint(p.touchable, CGPointMake(x, y)))) found = p;
    return found && screen_cover(x, y) < 0.1f ? found : nil;
}
bool web_at(double x, double y) {
    Page *p = page_at(x, y);
    if (p) [p tell:@{@"event": @"touched"}];
    return p != nil;
}
bool web_tap(double x, double y) {
    __block bool hit = false;
    dispatch_sync(dispatch_get_main_queue(), ^{
        Page *p = page_at(x, y);
        if (!(hit = p != nil)) return;
        [p tell:@{@"event": @"touched"}];
#if TARGET_OS_OSX
        [p.web.window makeFirstResponder:p.web];
        [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidBecomeKeyNotification object:p.web.window];
#else
        [p.web becomeFirstResponder];
#endif
        [p.web evaluateJavaScript:[NSString stringWithFormat:@"__tap(%f,%f)", (x - p.place.origin.x) / scale, (y - p.place.origin.y) / scale] inFrame:nil inContentWorld:WKContentWorld.defaultClientWorld
            completionHandler:^(id v, NSError *e) { dprintf(666, "WEB: tapped %s%s\n", [v description].UTF8String ?: "", e ? e.localizedDescription.UTF8String : ""); }];
    });
    return hit;
}

void web_picture(uint32_t *bgra, unsigned width, unsigned height) {
#if TARGET_OS_OSX
    uint32_t *under = calloc((size_t) width * height, 4);
    CGColorSpaceRef rgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(under, width, height, 8, width * 4, rgb, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(rgb);
    dispatch_group_t g = dispatch_group_create();
    dispatch_sync(dispatch_get_main_queue(), ^{
        for (NSNumber *s in sessions) for (Page *p in sessions[s].allValues) {
            if (CGRectIsEmpty(p.place)) continue;
            const CGRect r = CGRectMake(p.place.origin.x, height - p.place.origin.y - p.place.size.height, p.place.size.width, p.place.size.height);
            dispatch_group_enter(g);
            [p.web takeSnapshotWithConfiguration:nil completionHandler:^(NSImage *image, NSError *e) {
                CGImageRef i = [image CGImageForProposedRect:NULL context:nil hints:nil];
                if (i) CGContextDrawImage(c, r, i);
                dispatch_group_leave(g);
            }];
        }
    });
    dispatch_group_wait(g, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
    dispatch_sync(dispatch_get_main_queue(), ^{ CGContextFlush(c); });
    for (size_t i = 0; i < (size_t) width * height; i++) {
        const uint32_t a = 255 - (bgra[i] >> 24), u = under[i];
        if (!a) continue;
        uint32_t out = 0xff000000;
        for (unsigned k = 0; k < 24; k += 8) { const uint32_t v = (bgra[i] >> k & 255) + (u >> k & 255) * a / 255; out |= (v > 255 ? 255 : v) << k; }
        bgra[i] = out;
    }
    CGContextRelease(c);
    free(under);
#endif
}

void web_start(WEB_VIEW *view, double of, NSString *file) {
    // JavaScriptCore would reserve 4 GB of our addresses, which Android's processes need. Pages run elsewhere;
    // here it only takes their results apart.
    setenv("JSC_structureHeapSizeInKB", "131072", 1);
    // Let JavaScriptCore create its allocator threads before Android's
    // boot broadcasts can fill the host thread table. Stores stay per UID.
    (void) WKWebsiteDataStore.nonPersistentDataStore;
    behind = view; scale = of; list = file;
    stores = [NSMutableDictionary dictionaryWithContentsOfFile:list] ?: [NSMutableDictionary new];
    sessions = [NSMutableDictionary new]; asked = [NSMutableDictionary new]; windows = [NSMutableDictionary new];
    static const struct web_host host = {.message = message, .gone = gone};
    web_shown = shown;
    web_host(&host);
}
void web_erase(NSString *path) {
    NSDictionary<NSString *, NSString *> *all = [NSDictionary dictionaryWithContentsOfFile:path];
    [NSFileManager.defaultManager removeItemAtPath:path error:nil];
    if (!all.count) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        (void) WKWebsiteDataStore.nonPersistentDataStore;           // WebKit crashes if this is the first that it hears
        for (NSString *user in all) {
            NSUUID *id = [[NSUUID alloc] initWithUUIDString:all[user]];
            if (id) [WKWebsiteDataStore removeDataStoreForIdentifier:id completionHandler:^(NSError *e) { if (e) NSLog(@"web: %@", e); }];
        }
    });
}
