package com.android.webview.chromium;

import android.webkit.ValueCallback;
import android.webkit.WebView;
import org.json.JSONObject;

/** The cookies of this app, which WebKit keeps. */
final class Cookies extends EmptyCookieManager {
    private boolean accept = true, thirdParty;

    private static Object ask(Object... message) {
        Host host = Host.get();
        return host == null ? null : host.ask(Host.of(message));
    }
    private static void ask(ValueCallback<Boolean> callback, Object... message) {
        Host host = Host.get();
        if (host == null) { WebViewChromiumFactoryProviderForT.answer(callback, false); return; }
        android.os.Looper own = android.os.Looper.myLooper();
        android.os.Handler handler = own == null ? WebViewChromiumFactoryProviderForT.main : new android.os.Handler(own);
        host.send(Host.of(message), m -> { if (callback != null) handler.post(() -> callback.onReceiveValue(m.optBoolean("value"))); });
    }
    private static String full(String url) { return url == null ? "" : url.contains("://") ? url : "https://" + url; }

    @Override public synchronized void setAcceptCookie(boolean accept) { this.accept = accept; }
    @Override public synchronized boolean acceptCookie() { return accept; }
    @Override public synchronized void setAcceptThirdPartyCookies(WebView view, boolean accept) { thirdParty = accept; }
    @Override public synchronized boolean acceptThirdPartyCookies(WebView view) { return thirdParty; }

    @Override public void setCookie(String url, String value) { if (value != null) ask("do", "setcookie", "url", full(url), "value", value); }
    @Override public void setCookie(String url, String value, ValueCallback<Boolean> callback) {
        ask(callback, "do", "setcookie", "url", full(url), "value", value == null ? "" : value);
    }
    @Override public String getCookie(String url) {
        Object all = ask("do", "cookies", "url", full(url));
        return all instanceof String && !((String) all).isEmpty() ? (String) all : null;
    }
    @Override public String getCookie(String url, boolean privateBrowsing) { return getCookie(url); }
    @Override public boolean hasCookies() { return Boolean.TRUE.equals(ask("do", "hascookies")); }
    @Override public boolean hasCookies(boolean privateBrowsing) { return hasCookies(); }
    @Override public void removeAllCookie() { ask("do", "dropcookies"); }
    @Override public void removeSessionCookie() { ask("do", "dropsession"); }
    @Override public void removeAllCookies(ValueCallback<Boolean> callback) { ask(callback, "do", "dropcookies"); }
    @Override public void removeSessionCookies(ValueCallback<Boolean> callback) { ask(callback, "do", "dropsession"); }
}
