package android.webkit;
import android.graphics.Rect;
import android.os.Bundle;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.ViewGroup;
/** An inner class of WebView; build.sh has the interfaces call it so. */
public class WebView$PrivateAccess {
    public native int super_getScrollBarStyle();
    public native boolean super_performAccessibilityAction(int action, Bundle arguments);
    public native boolean super_performLongClick();
    public native boolean super_setFrame(int left, int top, int right, int bottom);
    public native boolean super_dispatchKeyEvent(KeyEvent event);
    public native boolean super_onGenericMotionEvent(MotionEvent event);
    public native boolean super_onHoverEvent(MotionEvent event);
    public native boolean super_requestFocus(int direction, Rect previouslyFocusedRect);
    public native void super_setLayoutParams(ViewGroup.LayoutParams params);
    public native void setMeasuredDimension(int width, int height);
}
