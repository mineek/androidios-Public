package com.android.webview.chromium;

import android.content.Context;
import android.content.Intent;
import android.net.Uri;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.webkit.*;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.Executor;

/**
 * The WebView of this Android. Chromium cannot run in an iOS app: it takes 16 GB of addresses per
 * process, and its JavaScript wants to make code. So pages are shown by iOS's own engine (Page, Host).
 * Android looks for this class by its name.
 */
public final class WebViewChromiumFactoryProviderForT implements WebViewFactoryProvider {
    static final Handler main = new Handler(Looper.getMainLooper());

    public static WebViewFactoryProvider create(WebViewDelegate delegate) { return new WebViewChromiumFactoryProviderForT(); }

    /** Answers on the thread that asked, if it can, like Chromium. */
    static <T> void answer(ValueCallback<T> callback, T value) {
        if (callback == null) return;
        Looper own = Looper.myLooper();
        (own == null || own == Looper.getMainLooper() ? main : new Handler(own)).post(() -> callback.onReceiveValue(value));
    }

    static String userAgent() {
        return "Mozilla/5.0 (Linux; Android " + Build.VERSION.RELEASE + "; " + Build.MODEL + " Build/" + Build.ID +
                "; wv) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Mobile Safari/604.1";      // what it is: not Chrome
    }

    private final Statics statics = new EmptyStatics() {
        @Override public String getDefaultUserAgent(Context context) { return userAgent(); }
        @Override public void clearClientCertPreferences(Runnable onCleared) { if (onCleared != null) main.post(onCleared); }
        @Override public Uri[] parseFileChooserResult(int resultCode, Intent intent) {
            return resultCode == android.app.Activity.RESULT_OK && intent != null && intent.getData() != null ? new Uri[] {intent.getData()} : null;
        }
        @Override public void initSafeBrowsing(Context context, ValueCallback<Boolean> callback) { answer(callback, false); }
        @Override public void setSafeBrowsingWhitelist(List<String> hosts, ValueCallback<Boolean> callback) { answer(callback, true); }
        @Override public Uri getSafeBrowsingPrivacyPolicyUrl() { return Uri.parse("https://safebrowsing.google.com/"); }
    };
    private final GeolocationPermissions geolocation = new GeolocationPermissions() {
        @Override public void getOrigins(ValueCallback<java.util.Set<String>> callback) { answer(callback, Collections.emptySet()); }
        @Override public void getAllowed(String origin, ValueCallback<Boolean> callback) { answer(callback, false); }
    };
    private final WebStorage storage = new WebStorage() {
        @Override public void getOrigins(ValueCallback<Map> callback) { answer(callback, new HashMap()); }
        @Override public void getUsageForOrigin(String origin, ValueCallback<Long> callback) { answer(callback, 0L); }
        @Override public void getQuotaForOrigin(String origin, ValueCallback<Long> callback) { answer(callback, 0L); }
        @Override public void deleteAllData() { Host h = Host.get(); if (h != null) h.send(Host.of("do", "clear", "all", true)); }
    };
    private final CookieManager cookies = new Cookies();
    private final TracingController tracing = new EmptyTracingController() { };
    private final WebIconDatabase icons = new EmptyWebIconDatabase() { };
    private final WebViewDatabase database = new EmptyWebViewDatabase() { };
    private final ServiceWorkerWebSettings workerSettings = new EmptyServiceWorkerWebSettings() {
        private final Map<String, Object> values = new HashMap<>();
        @Override Object get(String name) { return values.get(name); }
        @Override void set(String name, Object value) { values.put(name, value); }
    };
    private final ServiceWorkerController workers = new EmptyServiceWorkerController() {
        @Override public ServiceWorkerWebSettings getServiceWorkerWebSettings() { return workerSettings; }
    };

    @Override public Statics getStatics() { return statics; }
    @Override public WebViewProvider createWebView(WebView view, WebView$PrivateAccess access) { return new Page(view, access); }
    @Override public GeolocationPermissions getGeolocationPermissions() { return geolocation; }
    @Override public CookieManager getCookieManager() { return cookies; }
    @Override public TokenBindingService getTokenBindingService() { return null; }
    @Override public TracingController getTracingController() { return tracing; }
    @Override public ServiceWorkerController getServiceWorkerController() { return workers; }
    @Override public WebIconDatabase getWebIconDatabase() { return icons; }
    @Override public WebStorage getWebStorage() { return storage; }
    @Override public WebViewDatabase getWebViewDatabase(Context context) { return database; }
    @Override public ClassLoader getWebViewClassLoader() { return getClass().getClassLoader(); }
}
