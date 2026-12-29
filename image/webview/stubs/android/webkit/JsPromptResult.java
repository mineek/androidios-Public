package android.webkit;
public class JsPromptResult extends JsResult {
    public JsPromptResult(ResultReceiver receiver) { super(receiver); }
    public native void confirm(String result);
    public native String getStringResult();
}
