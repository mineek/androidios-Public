package android.net;
public final class NetworkCapabilities {
    public static final int TRANSPORT_CELLULAR = 0, TRANSPORT_WIFI = 1, TRANSPORT_ETHERNET = 3;
    public static final int NET_CAPABILITY_NOT_METERED = 11, NET_CAPABILITY_INTERNET = 12, NET_CAPABILITY_NOT_RESTRICTED = 13, NET_CAPABILITY_TRUSTED = 14,
        NET_CAPABILITY_NOT_VPN = 15, NET_CAPABILITY_NOT_ROAMING = 18, NET_CAPABILITY_NOT_CONGESTED = 20, NET_CAPABILITY_NOT_SUSPENDED = 21,
        NET_CAPABILITY_NOT_VCN_MANAGED = 28;
    public static final class Builder {
        public Builder() {}
        public Builder addTransportType(int type) { return this; }
        public Builder addCapability(int capability) { return this; }
        public Builder setLinkDownstreamBandwidthKbps(int kbps) { return this; }
        public Builder setLinkUpstreamBandwidthKbps(int kbps) { return this; }
        public NetworkCapabilities build() { return null; }
    }
}
