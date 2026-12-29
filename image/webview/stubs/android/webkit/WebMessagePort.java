package android.webkit;
public abstract class WebMessagePort {
    public abstract static class WebMessageCallback { }
    public WebMessagePort() { }
    public abstract void postMessage(WebMessage message);
    public abstract void close();
    public abstract void setWebMessageCallback(WebMessageCallback callback);
    public abstract void setWebMessageCallback(WebMessageCallback callback, android.os.Handler handler);
}
