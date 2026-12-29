package com.android.webview.chromium;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.PixelFormat;
import android.graphics.PorterDuff;
import android.graphics.PorterDuffXfermode;
import android.view.SurfaceHolder;
import android.view.SurfaceView;

/**
 * Where a page is seen: SurfaceView leaves its window transparent there, and puts a picture behind
 * it. The app that composes the screen knows it by its mark (runtime/android/web.h) and shows the page.
 */
final class Hole extends SurfaceView implements SurfaceHolder.Callback {
    private static final int SIZE = 16;
    private final int page;
    private final Host host;

    Hole(Context context, Host host, int page) {
        super(context);
        this.host = host; this.page = page;
        SurfaceHolder holder = getHolder();
        holder.setFixedSize(SIZE, SIZE);
        holder.setFormat(PixelFormat.RGBA_8888);
        holder.addCallback(this);
    }
    private void mark(SurfaceHolder holder) {
        long magic = 0x616e64726f776562L;
        int[] words = {(int) magic, (int) (magic >>> 32), host.session, page, host.secret}, colors = new int[SIZE * SIZE];
        java.util.Arrays.fill(colors, 0xffffffff);
        for (int bit = 0; bit < 160; bit++)
            if ((words[bit / 32] >>> bit % 32 & 1) == 0) colors[bit / 3] &= ~(1 << 16 - bit % 3 * 8);      // red, green, blue
        Canvas canvas = holder.lockCanvas();
        if (canvas == null) return;
        Paint paint = new Paint();
        paint.setXfermode(new PorterDuffXfermode(PorterDuff.Mode.SRC));
        canvas.drawBitmap(Bitmap.createBitmap(colors, SIZE, SIZE, Bitmap.Config.ARGB_8888), 0, 0, paint);
        holder.unlockCanvasAndPost(canvas);
    }
    @Override public void surfaceCreated(SurfaceHolder holder) { }
    @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) { mark(holder); }
    @Override public void surfaceDestroyed(SurfaceHolder holder) { }
}
