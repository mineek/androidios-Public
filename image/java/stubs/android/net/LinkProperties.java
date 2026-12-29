package android.net;
public final class LinkProperties {
    public LinkProperties() {}
    public void setInterfaceName(String name) {}
    public void setMtu(int mtu) {}
    public boolean addDnsServer(java.net.InetAddress a) { return true; }
    public boolean addLinkAddress(LinkAddress a) { return true; }
    public boolean addRoute(RouteInfo r) { return true; }
}
