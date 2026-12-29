package com.android.webview.chromium;

import android.app.AlertDialog;
import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Insets;
import android.graphics.Paint;
import android.graphics.Picture;
import android.graphics.Rect;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.Message;
import android.os.SystemClock;
import android.util.Base64;
import android.util.Log;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.view.WindowMetrics;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;
import android.webkit.*;
import android.widget.AbsoluteLayout;
import android.widget.EditText;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.concurrent.Executor;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicInteger;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/** One WebView. Its page is in iOS's WebKit (app/Web.m); this tells the app of it and of what the app wants. */
final class Page extends EmptyWebView {
    private static final String BLANK = "about:blank", TAG = "WebView", URL_KEY = "WEBVIEW_IOS_URL";
    private static final AtomicInteger numbers = new AtomicInteger();
    private static final ExecutorService readers = Executors.newCachedThreadPool(r -> { Thread t = new Thread(r, "WebViewFiles"); t.setDaemon(true); return t; });
    private static final Map<WebView, Page> all = new java.util.WeakHashMap<>();
    final WebView view;
    private final WebView$PrivateAccess access;
    private final Handler handler = new Handler(Looper.myLooper() == null ? Looper.getMainLooper() : Looper.myLooper());
    private final Settings settings;
    private final int number = numbers.incrementAndGet();
    private final Map<String, Object> interfaces = new HashMap<>();
    private Host host;                     // once there is a page
    private Hole hole;
    private WebViewClient client = new WebViewClient();
    private WebChromeClient chrome;
    private DownloadListener downloads;
    private WebViewRenderProcessClient processClient;
    private String url, original, title;
    private JSONArray history = new JSONArray();
    private int index = -1, progress = 100, background = Color.WHITE, contentHeight, scrollX, scrollY;
    private String link;                   // that was last asked to open in a new window
    private boolean privately, paused, destroyed, horizontalOverlay = true, verticalOverlay;
    private JSONObject field;              // that has the page's focus
    private Typing typing;

    Page(WebView view, WebView$PrivateAccess access) {
        this.view = view; this.access = access;
        settings = new Settings();
        synchronized (all) { all.put(view, this); }
    }

    @Override public void init(Map<String, Object> interfaces, boolean privateBrowsing) {
        privately = privateBrowsing;
        view.setWillNotDraw(false);
        view.setFocusable(true);
        view.setFocusableInTouchMode(true);
        if (interfaces != null) interfaces.forEach((name, object) -> addJavascriptInterface(object, name));
    }

    // ---- the page in iOS -------------------------------------------------------

    /** Pages are made when there is something to show: apps set a lot before. */
    private boolean open() {
        if (host != null) return true;
        if (destroyed || (host = Host.get()) == null) return false;
        host.add(number, this);
        send("new", "private", privately, "gesture", settings.getMediaPlaybackRequiresUserGesture());
        settings.tell();
        for (Map.Entry<String, Object> i : interfaces.entrySet()) offer(i.getKey(), i.getValue());
        send("color", "color", background & 0xffffffffL);
        if (view.getWidth() > 0) size(view.getWidth(), view.getHeight());
        if (view.isAttachedToWindow()) addHole();
        return true;
    }
    void send(String what, Object... more) {
        if (host == null) return;
        JSONObject m = Host.of(more);
        try { m.put("do", what).put("view", number); } catch (JSONException e) { throw new IllegalArgumentException(e); }
        host.send(m);
    }
    private void addHole() {
        if (hole != null || host == null) return;
        hole = new Hole(view.getContext(), host, number);
        view.addView(hole, new AbsoluteLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT, 0, 0));
    }
    private void size(int width, int height) {
        if (width <= 0 || height <= 0) return;
        send("size", "width", width, "height", height);
        try {
            // The system's own bars and gestures stay Android's.
            WindowMetrics m = view.getContext().getSystemService(WindowManager.class).getMaximumWindowMetrics();
            Insets i = m.getWindowInsets().getInsets(WindowInsets.Type.systemBars() | WindowInsets.Type.mandatorySystemGestures() | WindowInsets.Type.systemGestures());
            Rect all = m.getBounds();
            send("touchable", "left", all.left + i.left, "top", all.top + i.top, "right", all.right - i.right, "bottom", all.bottom - i.bottom);
        } catch (RuntimeException e) { Log.w(TAG, "no window: " + e); }
    }

    /** A message from the page, on the thread that reads them. */
    void got(JSONObject m) {
        String event = m.optString("event");
        if (event.equals("interface")) Host.bridge().post(() -> answer(m, "value", invoke(m.optString("what"))));
        else if (event.equals("resource")) readers.execute(() -> resource(m));
        else handler.post(() -> {
            if (destroyed) { if (m.has("call")) answer(m); return; }
            handle(event, m);
        });
    }
    private void answer(JSONObject to, Object... more) {
        JSONObject m = Host.of(more);
        try { m.put("answer", to.optLong("call")); } catch (JSONException e) { throw new IllegalArgumentException(e); }
        Host h = host;
        if (h != null) h.send(m);
    }

    private void handle(String event, JSONObject m) {
        String at = m.optString("url", url == null ? BLANK : url);
        switch (event) {
            case "start":
                state(m); progress = 10;
                client.onPageStarted(view, url, null);
                client.doUpdateVisitedHistory(view, url, false);
                break;
            case "finish":
                state(m); progress = 100;
                if (chrome != null) chrome.onProgressChanged(view, 100);
                client.onPageCommitVisible(view, url);
                client.onPageFinished(view, url);
                break;
            case "history": state(m); break;
            case "visited": {
                String before = url;
                state(m);
                if (!url.equals(before)) client.doUpdateVisitedHistory(view, url, false);
                break;
            }
            case "title":
                state(m);
                if (chrome != null && title != null && !title.isEmpty()) chrome.onReceivedTitle(view, title);
                break;
            case "progress":
                progress = Math.max(m.optInt("progress"), 1);
                if (chrome != null && progress < 100) chrome.onProgressChanged(view, progress);
                break;
            case "fail":
                Log.w(TAG, m.optString("text") + " for " + at.substring(0, Math.min(200, at.length())));
                if (m.has("history")) state(m);
                boolean stays = m.optBoolean("stays");      // on the page that it was
                if (!stays) { url = at; client.onPageStarted(view, at, null); }
                progress = 100;
                client.onReceivedError(view, request(m), new WebResourceError() {
                    @Override public int getErrorCode() { return m.optInt("code", -1); }
                    @Override public CharSequence getDescription() { return m.optString("text"); }
                });
                if (chrome != null) chrome.onProgressChanged(view, 100);
                if (!stays) client.onPageFinished(view, at);
                break;
            case "http":
                try {
                    client.onReceivedHttpError(view, request(m), new WebResourceResponse(m.optString("type"), "utf-8", m.optInt("status"), "Error", map(m.optJSONObject("headers")), null));
                } catch (IllegalArgumentException e) { Log.w(TAG, "status " + m.optInt("status")); }
                break;
            case "override": {
                boolean taken = false;
                try { taken = client.shouldOverrideUrlLoading(view, request(m)); }
                finally { answer(m, "value", taken); }
                break;
            }
            case "download":
                if (downloads != null) downloads.onDownloadStart(at, settings.getUserAgentString(), m.optString("disposition"), m.optString("type"), m.optLong("size"));
                break;
            case "dialog": dialog(m, at); break;
            case "files": files(m); break;
            case "window": window(m); break;
            case "close": if (chrome != null) chrome.onCloseWindow(view); break;
            case "console":
                if (chrome == null || !chrome.onConsoleMessage(new ConsoleMessage(m.optString("text"), m.optString("source"), m.optInt("line"), level(m.optString("level")))))
                    Log.i("chromium", "[CONSOLE:" + m.optInt("line") + "] \"" + m.optString("text") + "\", source: " + m.optString("source"));
                break;
            case "height": {
                int now = m.optInt("height");
                if (now == contentHeight) break;
                contentHeight = now;
                ViewGroup.LayoutParams p = view.getLayoutParams();
                if (p != null && p.height == ViewGroup.LayoutParams.WRAP_CONTENT) view.requestLayout();
                break;
            }
            case "scroll": scrollX = m.optInt("x"); scrollY = m.optInt("y"); break;
            case "touched":
                if (!view.hasFocus()) view.requestFocus();
                // Android does not see these touches, and would turn the screen off.
                view.setKeepScreenOn(true);
                handler.removeCallbacks(rest); handler.postDelayed(rest, 30000);
                break;
            case "focus": focus(m); break;
            case "text": text(m); break;
            case "blur":
                if (field == null) break;
                field = null; typing = null;
                if (!view.hasFocus()) break;                 // the keyboard is for another view now
                keyboard().hideSoftInputFromWindow(view.getWindowToken(), 0);
                keyboard().restartInput(view);
                break;
        }
    }
    private final Runnable rest = () -> view().setKeepScreenOn(false);
    private WebView view() { return view; }

    private void state(JSONObject m) {
        url = m.optString("url", BLANK); title = m.optString("title", "");
        if (m.has("history")) { history = m.optJSONArray("history"); index = m.optInt("index", -1); }
        JSONArray item = history.optJSONArray(index);
        original = item == null ? url : item.optString(1, url);
    }
    private static Map<String, String> map(JSONObject o) {
        Map<String, String> r = new HashMap<>();
        if (o != null) for (Iterator<String> i = o.keys(); i.hasNext(); ) { String k = i.next(); r.put(k, o.optString(k)); }
        return r;
    }
    private static WebResourceRequest request(JSONObject m) {
        return new WebResourceRequest() {
            @Override public Uri getUrl() { return Uri.parse(m.optString("url")); }
            @Override public boolean isForMainFrame() { return m.optBoolean("main"); }
            @Override public boolean isRedirect() { return m.optBoolean("redirect"); }
            @Override public boolean hasGesture() { return m.optBoolean("gesture"); }
            @Override public String getMethod() { return m.optString("method", "GET"); }
            @Override public Map<String, String> getRequestHeaders() { return map(m.optJSONObject("headers")); }
        };
    }
    private static ConsoleMessage.MessageLevel level(String name) {
        switch (name) {
            case "error": return ConsoleMessage.MessageLevel.ERROR;
            case "warn": return ConsoleMessage.MessageLevel.WARNING;
            case "debug": return ConsoleMessage.MessageLevel.DEBUG;
            default: return ConsoleMessage.MessageLevel.LOG;
        }
    }

    // ---- what the app offers to its pages ------------------------------------------

    @Override public void addJavascriptInterface(Object object, String name) {
        if (object == null || name == null) return;
        synchronized (interfaces) { interfaces.put(name, object); }
        offer(name, object);
    }
    @Override public void removeJavascriptInterface(String name) {
        synchronized (interfaces) { interfaces.remove(name); }
        send("uninterface", "name", name);
    }
    private void offer(String name, Object object) {
        if (host == null) return;
        JSONArray methods = new JSONArray();
        for (Method m : object.getClass().getMethods()) if (m.isAnnotationPresent(JavascriptInterface.class)) methods.put(m.getName());
        send("interface", "name", name, "methods", methods);
    }
    /** [interface, method, [arguments]] to {"value": result} or {"error": text}. */
    private String invoke(String what) {
        try {
            JSONArray call = new JSONArray(what), given = call.optJSONArray(2);
            Object object;
            synchronized (interfaces) { object = interfaces.get(call.optString(0)); }
            int n = given == null ? 0 : given.length();
            if (object != null) for (Method m : object.getClass().getMethods()) {
                Class<?>[] types = m.getParameterTypes();
                if (!m.getName().equals(call.optString(1)) || types.length != n || !m.isAnnotationPresent(JavascriptInterface.class)) continue;
                Object[] arguments = new Object[n];
                for (int i = 0; i < n; i++) arguments[i] = convert(given.opt(i), types[i]);
                m.setAccessible(true);
                Object r = m.invoke(object, arguments);
                if (m.getReturnType() == void.class) return "{}";
                if (r instanceof Character) r = r.toString();
                if (r instanceof Float || r instanceof Double) { double d = ((Number) r).doubleValue(); if (Double.isNaN(d) || Double.isInfinite(d)) r = null; }
                if (!(r instanceof String || r instanceof Number || r instanceof Boolean)) r = JSONObject.NULL;
                return Host.of("value", r).toString();
            }
            return Host.of("error", "Method not found").toString();
        } catch (InvocationTargetException e) {
            Log.w(TAG, "in a method that pages can call", e.getCause());
            return Host.of("error", "Java exception was raised during method invocation").toString();
        } catch (JSONException | IllegalAccessException | RuntimeException e) {
            Log.w(TAG, "a call from a page: " + e);
            return Host.of("error", String.valueOf(e.getMessage())).toString();
        }
    }
    private static Object convert(Object v, Class<?> to) {
        if (v == JSONObject.NULL) v = null;
        if (to == String.class) return v == null ? null : v instanceof Double && (Double) v == Math.rint((Double) v) && Math.abs((Double) v) < 1e15 ? String.valueOf(((Double) v).longValue()) : v.toString();
        if (to == boolean.class) return v instanceof Boolean && (Boolean) v;
        if (to.isArray()) {
            if (!(v instanceof JSONArray)) return null;
            JSONArray a = (JSONArray) v;
            Object r = java.lang.reflect.Array.newInstance(to.getComponentType(), a.length());
            for (int i = 0; i < a.length(); i++) java.lang.reflect.Array.set(r, i, convert(a.opt(i), to.getComponentType()));
            return r;
        }
        Number n = v instanceof Number ? (Number) v : 0;
        if (to == int.class) return n.intValue();
        if (to == long.class) return n.longValue();
        if (to == double.class) return n.doubleValue();
        if (to == float.class) return n.floatValue();
        if (to == short.class) return n.shortValue();
        if (to == byte.class) return n.byteValue();
        if (to == char.class) return (char) n.intValue();
        return null;
    }

    // ---- files of Android ------------------------------------------------------------

    private void resource(JSONObject m) {
        Uri u = Uri.parse(m.optString("url"));
        InputStream in = null;
        String type = null;
        try {
            m.put("main", false);
            WebResourceResponse own = client.shouldInterceptRequest(view, request(m));
            if (own != null) { in = own.getData(); type = own.getMimeType(); }
            else {
                Context context = view.getContext();
                String path = u.getPath() == null ? "" : u.getPath();
                if ("content".equals(u.getScheme())) {
                    ContentResolver resolver = context.getContentResolver();
                    if (settings.getAllowContentAccess()) { type = resolver.getType(u); in = resolver.openInputStream(u); }
                } else if (path.startsWith("/android_asset/")) in = context.getAssets().open(path.substring(15), android.content.res.AssetManager.ACCESS_STREAMING);
                else if (path.startsWith("/android_res/")) {
                    String[] parts = path.substring(13).split("/");      // drawable/name.png
                    String name = parts[parts.length - 1];
                    int dot = name.indexOf('.');
                    int id = context.getResources().getIdentifier(dot < 0 ? name : name.substring(0, dot), parts[0], context.getPackageName());
                    if (id != 0) in = context.getResources().openRawResource(id);
                } else if (settings.getAllowFileAccess()) in = new FileInputStream(new File(path));
                if (type == null) type = MimeTypeMap.getSingleton().getMimeTypeFromExtension(MimeTypeMap.getFileExtensionFromUrl(Uri.encode(path, "/")).toLowerCase());
                if (type == null) type = path.endsWith(".js") || path.endsWith(".mjs") ? "text/javascript" : path.endsWith(".wasm") ? "application/wasm" : path.endsWith(".json") ? "application/json" : "application/octet-stream";
            }
            byte[] data = in == null ? null : all(in);
            if (data == null) answer(m); else answer(m, "data", Base64.encodeToString(data, Base64.NO_WRAP), "type", type == null ? "text/html" : type);
        } catch (IOException | JSONException | RuntimeException e) {
            Log.w(TAG, "cannot read " + u + ": " + e);
            answer(m);
        }
    }
    private static byte[] all(InputStream in) throws IOException {
        try (InputStream i = in) { return i.readAllBytes(); }
    }
    private void files(JSONObject m) {
        ValueCallback<Uri[]> chosen = uris -> readers.execute(() -> {
            JSONArray files = new JSONArray();
            if (uris != null) for (Uri u : uris) try {
                String name = u.getLastPathSegment() == null ? "file" : u.getLastPathSegment();
                ContentResolver resolver = view.getContext().getContentResolver();
                try (android.database.Cursor c = "content".equals(u.getScheme()) ? resolver.query(u, new String[] {android.provider.OpenableColumns.DISPLAY_NAME}, null, null, null) : null) {
                    if (c != null && c.moveToFirst() && c.getString(0) != null) name = c.getString(0);
                }
                files.put(Host.of("name", name, "data", Base64.encodeToString(all(resolver.openInputStream(u)), Base64.NO_WRAP)));
            } catch (IOException | RuntimeException e) { Log.w(TAG, "cannot read " + u + ": " + e); }
            answer(m, "files", files);
        });
        boolean many = m.optBoolean("many");
        if (chrome == null || !chrome.onShowFileChooser(view, chosen, new WebChromeClient.FileChooserParams() {
            @Override public int getMode() { return many ? MODE_OPEN_MULTIPLE : MODE_OPEN; }
            @Override public String[] getAcceptTypes() { return new String[] {""}; }
            @Override public boolean isCaptureEnabled() { return false; }
            @Override public CharSequence getTitle() { return null; }
            @Override public String getFilenameHint() { return null; }
            @Override public Intent createIntent() { return new Intent(Intent.ACTION_GET_CONTENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*").putExtra(Intent.EXTRA_ALLOW_MULTIPLE, many); }
        })) answer(m);
    }

    // ---- windows and dialogs -------------------------------------------------------------

    private void window(JSONObject m) {
        if (chrome == null) { answer(m, "value", false); return; }
        WebView.WebViewTransport transport = view.new WebViewTransport();
        Message result = Message.obtain(new Handler(handler.getLooper(), message -> {
            WebView to = transport.getWebView();
            Page page;
            synchronized (all) { page = to == null ? null : all.get(to); }
            if (page != null) {
                if (page.open()) { page.send("adopt", "window", m.optLong("window")); page.settings.tell(); page.size(to.getWidth(), to.getHeight()); }
            } else send("refuse", "window", m.optLong("window"));
            return true;
        }), 0, transport);
        link = m.optString("url");
        boolean taken = chrome.onCreateWindow(view, false, m.optBoolean("gesture"), result);
        answer(m, "value", taken);
    }
    private void dialog(JSONObject m, String at) {
        String kind = m.optString("kind"), text = m.optString("text"), value = m.optString("value");
        JsPromptResult[] result = new JsPromptResult[1];
        result[0] = new JsPromptResult(r -> {
            String given = result[0].getStringResult();
            answer(m, "ok", r.getResult(), "value", given == null ? "" : given);
        });
        if (chrome != null && (kind.equals("alert") ? chrome.onJsAlert(view, at, text, result[0]) : kind.equals("confirm") ? chrome.onJsConfirm(view, at, text, result[0])
                : chrome.onJsPrompt(view, at, text, value, result[0]))) return;
        try {
            EditText input = kind.equals("prompt") ? new EditText(view.getContext()) : null;
            AlertDialog.Builder b = new AlertDialog.Builder(view.getContext()).setMessage(text).setOnCancelListener(d -> result[0].cancel())
                    .setPositiveButton(android.R.string.ok, (d, w) -> { if (input != null) result[0].confirm(input.getText().toString()); else result[0].confirm(); });
            if (input != null) { input.setText(value); b.setView(input); }
            if (!kind.equals("alert")) b.setNegativeButton(android.R.string.cancel, (d, w) -> result[0].cancel());
            b.show();
        } catch (RuntimeException e) { result[0].cancel(); }     // no activity to show it in
    }

    // ---- typing ------------------------------------------------------------------------------

    private InputMethodManager keyboard() { return view.getContext().getSystemService(InputMethodManager.class); }
    private void focus(JSONObject m) {
        field = m; typing = null;
        if (!view.hasFocus()) view.requestFocus();
        keyboard().restartInput(view);
        keyboard().showSoftInput(view, 0);
    }
    private static boolean secret(JSONObject field) { return field.optString("type").equals("password"); }
    // What the page has now. While someone types it lags behind.
    private void text(JSONObject m) {
        if (field == null) return;
        field = m;
        handler.removeCallbacks(compare);
        handler.postDelayed(compare, Math.max(0, Typing.last + 600 - SystemClock.uptimeMillis()));
    }
    private final Runnable compare = () -> {
        if (field() == null || typing() == null) return;
        String has = typing().getEditable().toString(), now = field().optString("text");
        if (secret(field()) ? has.length() == now.length() : has.equals(now)) return;
        forget();
        keyboard().restartInput(view());
    };
    private JSONObject field() { return field; }
    private Typing typing() { return typing; }
    private void forget() { typing = null; }
    @Override public void onFocusChanged(boolean focused, int direction, Rect previous) { if (!focused && field != null) send("leave"); }
    @Override public boolean onCheckIsTextEditor() { return field != null; }
    @Override public InputConnection onCreateInputConnection(EditorInfo info) {
        if (field == null) return null;
        Typing.describe(info, field.optString("type"), field.optString("mode"), field.optString("hint"), field.optBoolean("form"));
        String text = field.optString("text");
        info.initialSelStart = Math.min(field.optInt("start"), text.length()); info.initialSelEnd = Math.min(field.optInt("end"), text.length());
        if (!secret(field)) info.setInitialSurroundingText(text);
        return typing = new Typing(this, text, info.initialSelStart, info.initialSelEnd);
    }
    private boolean key(KeyEvent event) {
        if (field == null) return false;
        if (typing == null) typing = new Typing(this, field.optString("text"), field.optInt("start"), field.optInt("end"));
        return typing.key(event);
    }
    @Override public boolean onKeyDown(int code, KeyEvent event) { return key(event); }
    @Override public boolean onKeyUp(int code, KeyEvent event) { return key(event); }

    // ---- loading ------------------------------------------------------------

    private boolean ready(String to) {
        if (open()) return true;
        handler.post(() -> { if (!destroyed) handle("fail", Host.of("url", to, "code", WebViewClient.ERROR_HOST_LOOKUP, "text", "net::ERR_INTERNET_DISCONNECTED", "main", true)); });
        return false;
    }
    @Override public void loadUrl(String url) { loadUrl(url, null); }
    @Override public void loadUrl(String to, Map<String, String> headers) {
        String page = to == null || to.trim().isEmpty() ? BLANK : to.trim();
        if (page.regionMatches(true, 0, "javascript:", 0, 11)) { evaluateJavaScript(Uri.decode(page.substring(11)), null); return; }
        if (!ready(page)) return;
        url = original = page;
        send("load", "url", page, "headers", new JSONObject(headers == null ? Collections.emptyMap() : headers), "cache", cache());
    }
    private int cache() { int mode = settings.getCacheMode(); return mode == WebSettings.LOAD_NO_CACHE ? 2 : mode == WebSettings.LOAD_CACHE_ELSE_NETWORK || mode == WebSettings.LOAD_CACHE_ONLY ? 1 : 0; }
    @Override public void postUrl(String to, byte[] data) {
        if (!ready(to)) return;
        url = original = to;
        send("post", "url", to, "body", Base64.encodeToString(data == null ? new byte[0] : data, Base64.NO_WRAP));
    }
    @Override public void loadData(String data, String type, String encoding) {
        byte[] bytes;
        if ("base64".equalsIgnoreCase(encoding)) {
            try { bytes = Base64.decode(data, Base64.DEFAULT); } catch (IllegalArgumentException e) { bytes = new byte[0]; }
        } else bytes = Uri.decode(data == null ? "" : data).getBytes(StandardCharsets.UTF_8);
        show(bytes, type, null);
    }
    @Override public void loadDataWithBaseURL(String base, String data, String type, String encoding, String historyUrl) {
        show((data == null ? "" : data).getBytes(StandardCharsets.UTF_8), type, base);
    }
    private void show(byte[] data, String type, String base) {
        String at = base == null || base.isEmpty() || base.startsWith("data:") ? BLANK : base;
        if (!ready(at)) return;
        String kind = type == null || type.isEmpty() ? "text/html" : type.split(";")[0].trim();
        url = original = at;
        send("data", "data", Base64.encodeToString(data, Base64.NO_WRAP), "type", kind, "base", at);
    }
    @Override public void reload() { send("reload"); }
    @Override public void stopLoading() { send("stop"); }
    @Override public void destroy() {
        send("destroy");
        destroyed = true;
        if (host != null) host.remove(number);
        client = new WebViewClient(); chrome = null;
    }
    @Override public void evaluateJavaScript(String script, ValueCallback<String> callback) {
        if (!open()) { WebViewChromiumFactoryProviderForT.answer(callback, "null"); return; }
        JSONObject m = Host.of("do", "eval", "view", number, "script", script == null ? "" : script);
        if (callback == null) host.send(m); else host.send(m, a -> handler.post(() -> callback.onReceiveValue(a.optString("value", "null"))));
    }
    @Override public void postMessageToMainFrame(WebMessage message, Uri origin) {
        evaluateJavaScript("dispatchEvent(new MessageEvent('message',{data:" + JSONObject.quote(message.getData()) + "}))", null);
    }
    @Override public void saveWebArchive(String name, boolean automatic, ValueCallback<String> callback) { WebViewChromiumFactoryProviderForT.answer(callback, null); }
    @Override public void insertVisualStateCallback(long id, WebView.VisualStateCallback callback) { handler.postDelayed(() -> callback.onComplete(id), 50); }
    @Override public void documentHasImages(Message response) {
        evaluateJavaScript("document.images.length>0", v -> { response.arg1 = "true".equals(v) ? 1 : 0; response.sendToTarget(); });
    }
    @Override public WebMessagePort[] createWebMessageChannel() { return new WebMessagePort[] {new Port(), new Port()}; }
    private static final class Port extends EmptyWebMessagePort { }

    @Override public boolean canGoBack() { return canGoBackOrForward(-1); }
    @Override public boolean canGoForward() { return canGoBackOrForward(1); }
    @Override public boolean canGoBackOrForward(int steps) { return index + steps >= 0 && index + steps < history.length(); }
    @Override public void goBack() { goBackOrForward(-1); }
    @Override public void goForward() { goBackOrForward(1); }
    @Override public void goBackOrForward(int steps) { if (steps != 0 && canGoBackOrForward(steps)) send("go", "steps", steps); }
    @Override public void clearCache(boolean files) { Host h = Host.get(); if (h != null) h.send(Host.of("do", "clear")); }
    @Override public boolean pageUp(boolean top) { evaluateJavaScript(top ? "scrollTo(0,0)" : "scrollBy(0,-innerHeight/2)", null); return true; }
    @Override public boolean pageDown(boolean bottom) { evaluateJavaScript(bottom ? "scrollTo(0,document.documentElement.scrollHeight)" : "scrollBy(0,innerHeight/2)", null); return true; }

    // ---- what it is asked -----------------------------------------------------

    @Override public String getUrl() { return url; }
    @Override public String getOriginalUrl() { return original; }
    @Override public String getTitle() { return title; }
    @Override public int getProgress() { return progress; }
    @Override public int getContentHeight() { return (int) (contentHeight / getScale()); }
    @Override public int getContentWidth() { return view.getWidth(); }
    @Override public float getScale() { return view.getResources().getDisplayMetrics().density; }
    @Override public WebSettings getSettings() { return settings; }
    @Override public WebBackForwardList copyBackForwardList() { return new History(history, index); }
    @Override public WebBackForwardList saveState(Bundle state) {
        if (url == null || state == null) return null;
        state.putString(URL_KEY, url);
        return copyBackForwardList();
    }
    @Override public WebBackForwardList restoreState(Bundle state) {
        String to = state == null ? null : state.getString(URL_KEY);
        if (to == null) return null;
        loadUrl(to);
        return copyBackForwardList();
    }
    @Override public WebView.HitTestResult getHitTestResult() {
        try {          // Android makes these for its WebView only
            Class<WebView.HitTestResult> type = WebView.HitTestResult.class;
            WebView.HitTestResult r = type.getConstructor().newInstance();
            if (link != null) {
                type.getMethod("setType", int.class).invoke(r, WebView.HitTestResult.SRC_ANCHOR_TYPE);
                type.getMethod("setExtra", String.class).invoke(r, link);
            }
            return r;
        } catch (ReflectiveOperationException e) { return null; }
    }
    @Override public void requestFocusNodeHref(Message to) {
        if (to == null) return;
        Bundle data = new Bundle();
        data.putString("url", link);
        to.setData(data); to.sendToTarget();
    }
    @Override public void setDownloadListener(DownloadListener listener) { downloads = listener; }
    @Override public Picture capturePicture() { return new Picture(); }
    @Override public android.print.PrintDocumentAdapter createPrintDocumentAdapter(String name) {
        return new android.print.PrintDocumentAdapter() {
            @Override public void onLayout(android.print.PrintAttributes old, android.print.PrintAttributes now, android.os.CancellationSignal cancel, LayoutResultCallback callback, Bundle extras) { callback.onLayoutFailed(null); }
            @Override public void onWrite(android.print.PageRange[] pages, android.os.ParcelFileDescriptor to, android.os.CancellationSignal cancel, WriteResultCallback callback) { callback.onWriteFailed(null); }
        };
    }
    @Override public void setWebViewClient(WebViewClient client) { this.client = client == null ? new WebViewClient() : client; }
    @Override public WebViewClient getWebViewClient() { return client; }
    @Override public void setWebChromeClient(WebChromeClient client) { chrome = client; }
    @Override public WebChromeClient getWebChromeClient() { return chrome; }
    @Override public void setWebViewRenderProcessClient(Executor executor, WebViewRenderProcessClient client) { processClient = client; }
    @Override public WebViewRenderProcessClient getWebViewRenderProcessClient() { return processClient; }
    @Override public void onPause() { paused = true; send("pause", "value", true); }
    @Override public void onResume() { paused = false; send("pause", "value", false); }
    @Override public boolean isPaused() { return paused; }
    @Override public void setHorizontalScrollbarOverlay(boolean overlay) { horizontalOverlay = overlay; }
    @Override public void setVerticalScrollbarOverlay(boolean overlay) { verticalOverlay = overlay; }
    @Override public boolean overlayHorizontalScrollbar() { return horizontalOverlay; }
    @Override public boolean overlayVerticalScrollbar() { return verticalOverlay; }
    @Override public int getRendererRequestedPriority() { return WebView.RENDERER_PRIORITY_IMPORTANT; }

    private static final class History extends EmptyWebBackForwardList {
        private final JSONArray all;
        private final int index;
        History(JSONArray all, int index) { this.all = all; this.index = index; }
        @Override public int getSize() { return all.length(); }
        @Override public int getCurrentIndex() { return index; }
        @Override public WebHistoryItem getCurrentItem() { return getItemAtIndex(index); }
        @Override public WebHistoryItem getItemAtIndex(int i) { return all.optJSONArray(i) == null ? null : new Item(all.optJSONArray(i)); }
        @Override protected WebBackForwardList clone() { return new History(all, index); }
    }
    private static final class Item extends EmptyWebHistoryItem {
        private final JSONArray of;
        Item(JSONArray of) { this.of = of; }
        @Override public String getUrl() { return of.optString(0); }
        @Override public String getOriginalUrl() { return of.optString(1); }
        @Override public String getTitle() { return of.optString(2); }
        @Override protected WebHistoryItem clone() { return new Item(of); }
    }

    // ---- being a view -----------------------------------------------------------

    @Override public WebViewProvider.ViewDelegate getViewDelegate() { return this; }
    @Override public WebViewProvider.ScrollDelegate getScrollDelegate() { return this; }
    @Override public void setLayoutParams(ViewGroup.LayoutParams params) { access.super_setLayoutParams(params); }
    @Override public boolean setFrame(int left, int top, int right, int bottom) { return access.super_setFrame(left, top, right, bottom); }
    @Override public boolean performLongClick() { return access.super_performLongClick(); }
    @Override public boolean dispatchKeyEvent(KeyEvent event) { return access.super_dispatchKeyEvent(event); }
    @Override public boolean onGenericMotionEvent(MotionEvent event) { return access.super_onGenericMotionEvent(event); }
    @Override public boolean onHoverEvent(MotionEvent event) { return access.super_onHoverEvent(event); }
    @Override public boolean requestFocus(int direction, Rect from) { return access.super_requestFocus(direction, from); }
    @Override public boolean performAccessibilityAction(int action, Bundle arguments) { return access.super_performAccessibilityAction(action, arguments); }
    @Override public boolean onTouchEvent(MotionEvent event) { return true; }
    @Override public Handler getHandler(Handler original) { return original; }
    @Override public View findFocus(View original) { return original; }
    @Override public boolean shouldDelayChildPressedState() { return true; }
    @Override public void setBackgroundColor(int color) { background = color; send("color", "color", color & 0xffffffffL); view.invalidate(); }
    @Override public void onAttachedToWindow() { addHole(); }
    @Override public void onSizeChanged(int w, int h, int ow, int oh) { size(w, h); }
    @Override public int computeVerticalScrollOffset() { return scrollY; }
    @Override public int computeVerticalScrollRange() { return Math.max(contentHeight, view.getHeight()); }
    @Override public int computeVerticalScrollExtent() { return view.getHeight(); }
    @Override public int computeHorizontalScrollOffset() { return scrollX; }
    @Override public int computeHorizontalScrollRange() { return view.getWidth(); }
    @Override public void onMeasure(int width, int height) {
        int mode = View.MeasureSpec.getMode(height), h = View.MeasureSpec.getSize(height), w = View.MeasureSpec.getSize(width);
        if (mode != View.MeasureSpec.EXACTLY) h = mode == View.MeasureSpec.AT_MOST ? Math.min(h, contentHeight) : contentHeight;
        access.setMeasuredDimension(w, h);
        if (hole != null) hole.measure(View.MeasureSpec.makeMeasureSpec(w, View.MeasureSpec.EXACTLY), View.MeasureSpec.makeMeasureSpec(h, View.MeasureSpec.EXACTLY));
    }
    @Override public void onDraw(Canvas canvas) { canvas.drawColor(background); }     // until the page is there

    private final class Settings extends EmptyWebSettings {
        private final Map<String, Object> values = new HashMap<>();
        Settings() {
            set("UserAgentString", null);
            set("TextZoom", 100); set("MinimumFontSize", 8); set("MinimumLogicalFontSize", 8); set("DefaultFontSize", 16); set("DefaultFixedFontSize", 13);
            set("DefaultTextEncodingName", "UTF-8"); set("StandardFontFamily", "sans-serif"); set("SansSerifFontFamily", "sans-serif"); set("SerifFontFamily", "serif");
            set("FixedFontFamily", "monospace"); set("CursiveFontFamily", "cursive"); set("FantasyFontFamily", "fantasy");
            set("LoadsImagesAutomatically", true); set("BuiltInZoomControls", false); set("DisplayZoomControls", true); set("AllowContentAccess", true);
            set("MediaPlaybackRequiresUserGesture", true); set("CacheMode", LOAD_DEFAULT); set("MixedContentMode", MIXED_CONTENT_NEVER_ALLOW);
            set("LayoutAlgorithm", LayoutAlgorithm.NARROW_COLUMNS); set("DefaultZoom", ZoomDensity.MEDIUM); set("PluginState", PluginState.OFF); set("SafeBrowsingEnabled", true); set("AllowFileAccess", view.getContext().getApplicationInfo().targetSdkVersion < 30);
        }
        @Override synchronized Object get(String name) { return values.get(name); }
        @Override synchronized void set(String name, Object value) {
            if (name.equals("UserAgentString") && (value == null || ((String) value).isEmpty())) value = WebViewChromiumFactoryProviderForT.userAgent();
            values.put(name, value);
            if (settings != null) tell(name, value);
        }
        private void tell(String name, Object value) {
            switch (name) {
                case "UserAgentString": send("settings", "agent", value); break;
                case "JavaScriptEnabled": send("settings", "script", value); break;
                case "TextZoom": send("settings", "text", value); break;
            }
        }
        synchronized void tell() {
            if (!values.containsKey("JavaScriptEnabled")) values.put("JavaScriptEnabled", false);
            for (Map.Entry<String, Object> v : values.entrySet()) tell(v.getKey(), v.getValue());
            send("settings", "zoom", zoom, "windows", windows);
        }
        @Override public synchronized void setUserAgentString(String agent) { set("UserAgentString", agent); }
        private boolean zoom = true;
        @Override public void setSupportZoom(boolean support) { zoom = support; send("settings", "zoom", zoom); }
        @Override public boolean supportZoom() { return zoom; }
        private boolean windows;
        @Override public void setSupportMultipleWindows(boolean support) { windows = support; send("settings", "windows", windows); }
        @Override public boolean supportMultipleWindows() { return windows; }
    }
}
