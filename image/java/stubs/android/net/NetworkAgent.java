package android.net;
import android.content.Context;
import android.os.Looper;
public abstract class NetworkAgent {
    public NetworkAgent(Context c, Looper l, String tag, NetworkCapabilities n, LinkProperties p, NetworkScore s, NetworkAgentConfig config, NetworkProvider provider) {}
    public Network register() { return null; }
    public void markConnected() {}
    public void unregister() {}
    public final void sendLinkProperties(LinkProperties p) {}
    public final void sendNetworkCapabilities(NetworkCapabilities n) {}
    public void onValidationStatus(int status, Uri redirect) {}
}
