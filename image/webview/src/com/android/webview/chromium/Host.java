package com.android.webview.chromium;

import android.os.Handler;
import android.os.HandlerThread;
import android.os.StrictMode;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;
import android.util.SparseArray;
import java.io.DataInputStream;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.HashMap;
import java.util.Map;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import org.json.JSONException;
import org.json.JSONObject;

/**
 * The app that this Android runs in: it has iOS show the pages (app/Web.m). One connection for the
 * process, /dev/ios-web; messages are JSON, each after its size. runtime/android/web.h has the rest.
 */
final class Host {
    interface Answer { void got(JSONObject message); }

    private static Host host;
    private final FileOutputStream out;
    private final DataInputStream in;
    private final SparseArray<Page> pages = new SparseArray<>();
    private final Map<Integer, Answer> waiting = new HashMap<>();
    private final AtomicInteger calls = new AtomicInteger();
    private final CountDownLatch met = new CountDownLatch(1);
    private boolean gone;
    int session, secret;

    private Host() throws IOException {
        out = new FileOutputStream("/dev/ios-web");
        in = new DataInputStream(new FileInputStream(out.getFD()));
        Thread reader = new Thread(this::read, "IosWeb");
        reader.setDaemon(true);
        reader.start();
        try { met.await(5, TimeUnit.SECONDS); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
    }

    /** Null if there is nobody to show pages. */
    static synchronized Host get() {
        if (host != null) return host.gone ? null : host;
        StrictMode.ThreadPolicy policy = StrictMode.allowThreadDiskWrites();       // it is no file on a disk
        try { host = new Host(); } catch (IOException e) { Log.e("WebView", "no pages: " + e); } finally { StrictMode.setThreadPolicy(policy); }
        return host;
    }

    private static HandlerThread bridge;
    /** Where the methods run that apps offer to their pages; Chromium calls it the same. */
    static synchronized Handler bridge() {
        if (bridge == null) { bridge = new HandlerThread("JavaBridge"); bridge.start(); }
        return new Handler(bridge.getLooper());
    }

    /** A message of names and values. */
    static JSONObject of(Object... pairs) {
        JSONObject o = new JSONObject();
        try {
            for (int i = 0; i < pairs.length; i += 2) o.put((String) pairs[i], pairs[i + 1]);
        } catch (JSONException e) { throw new IllegalArgumentException(e); }
        return o;
    }

    void send(JSONObject message) {
        byte[] text = message.toString().getBytes(StandardCharsets.UTF_8), all = new byte[text.length + 4];
        for (int i = 0; i < 4; i++) all[i] = (byte) (text.length >> 8 * i);
        System.arraycopy(text, 0, all, 4, text.length);
        StrictMode.ThreadPolicy policy = StrictMode.allowThreadDiskWrites();
        synchronized (out) {
            // Not with the stream, whose small writes StrictMode counts.
            try { for (int at = 0; at < all.length; ) at += Os.write(out.getFD(), all, at, all.length - at); } catch (IOException | ErrnoException e) { Log.e("WebView", "not sent: " + e); }
        }
        StrictMode.setThreadPolicy(policy);
    }
    void send(JSONObject message, Answer answer) {
        int call = calls.incrementAndGet();
        synchronized (waiting) { waiting.put(call, answer); }
        try { message.put("call", call); } catch (JSONException e) { throw new IllegalArgumentException(e); }
        send(message);
    }
    /** Waits for the answer, for what Android's API wants at once. */
    Object ask(JSONObject message) {
        CountDownLatch done = new CountDownLatch(1);
        Object[] value = new Object[1];
        send(message, m -> { value[0] = m.opt("value"); done.countDown(); });
        try {
            if (!done.await(3, TimeUnit.SECONDS)) Log.w("WebView", "no answer to " + message.opt("do"));
        } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
        return value[0];
    }

    void add(int number, Page page) { synchronized (pages) { pages.put(number, page); } }
    void remove(int number) { synchronized (pages) { pages.remove(number); } }

    private void read() {
        try {
            for (;;) {
                int size = Integer.reverseBytes(in.readInt());
                byte[] text = new byte[size];
                in.readFully(text);
                try { got(new JSONObject(new String(text, StandardCharsets.UTF_8))); }
                catch (JSONException | RuntimeException e) { Log.e("WebView", "a message that is none", e); }
            }
        } catch (IOException e) {
            gone = true;
            Log.e("WebView", "no more pages: " + e);
        }
    }
    private void got(JSONObject m) {
        if (m.has("secret")) {
            session = m.optInt("session"); secret = (int) m.optLong("secret");
            met.countDown();
        } else if (m.has("answer")) {
            Answer a;
            synchronized (waiting) { a = waiting.remove(m.optInt("answer")); }
            if (a != null) a.got(m);
        } else {
            Page p;
            synchronized (pages) { p = pages.get(m.optInt("view")); }
            if (p != null) p.got(m);
            else if (m.has("call")) send(of("answer", m.optLong("call")));
        }
    }
}
