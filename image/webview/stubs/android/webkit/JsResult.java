package android.webkit;
public class JsResult {
    public interface ResultReceiver { void onJsResultComplete(JsResult result); }
    public JsResult(ResultReceiver receiver) { }
    public final native void cancel();
    public final native void confirm();
    public final native boolean getResult();
}
