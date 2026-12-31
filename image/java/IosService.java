package com.androidios;

import android.content.Context;
import android.net.InetAddresses;
import android.net.IpPrefix;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.NetworkAgent;
import android.net.NetworkAgentConfig;
import android.net.NetworkCapabilities;
import android.net.NetworkProvider;
import android.net.NetworkScore;
import android.net.RouteInfo;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.UserManager;
import android.util.Log;
import com.android.server.SystemService;
import java.io.FileInputStream;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.util.ArrayList;
import java.util.List;

/**
 * Tells Android what iOS knows. It runs in system_server, which starts it because of
 * config_deviceSpecificSystemServices (see overlay). The network: iOS connects;
 * Android gets one network that looks like what iOS uses (runtime/android/network.c).
 * And the APKs that were opened with the app (Packages).
 */
public final class IosService extends SystemService {
    private static final String TAG = "IosService";
    private Handler handler;
    private NetworkProvider provider;
    private NetworkAgent agent;
    private int transport = -1;
    private String name;

    public IosService(Context context) { super(context); }

    @Override public void onStart() {
        // One UI needs the Bluetooth manager for Continuity Service. Keep the
        // guest radio off because there is no controller for it to open.
        if (new java.io.File("/system/etc/floating_feature.xml").isFile()) {
            android.content.ContentResolver settings = getContext().getContentResolver();
            android.provider.Settings.Global.putInt(settings, "bluetooth_on", 0);
            android.provider.Settings.Global.putInt(settings, "ble_scan_always_enabled", 0);
            // Samsung's Auto Hotspot and Continuity still try to start BLE
            // with both settings off. Reject those requests in the guest
            // manager before the Bluetooth process opens the missing HCI.
            UserManager users = getContext().getSystemService(UserManager.class);
            try {
                if (users != null && !users.hasUserRestriction(UserManager.DISALLOW_BLUETOOTH))
                    users.setUserRestriction(UserManager.DISALLOW_BLUETOOTH, true);
            } catch (SecurityException | UnsupportedOperationException e) {
                Log.w(TAG, "Cannot restrict Bluetooth in this guest", e);
            }
        }
    }

    @Override public void onBootPhase(int phase) {
        if (phase != PHASE_THIRD_PARTY_APPS_CAN_START) return;
        HandlerThread thread = new HandlerThread(TAG);
        thread.start();
        handler = new Handler(thread.getLooper());
        new Thread(this::watch, "IosNetwork").start();
        new Thread(new Packages(getContext()), "IosPackages").start();
    }

    private void watch() {
        try (FileInputStream in = new FileInputStream("/dev/ios-network")) {
            byte[] buffer = new byte[8192];
            for (int n; (n = in.read(buffer)) > 0; ) {
                String text = new String(buffer, 0, n);
                handler.post(() -> {
                    try { update(text); } catch (RuntimeException e) { Log.e(TAG, "network: " + text, e); }
                });
            }
        } catch (java.io.IOException e) { Log.e(TAG, "no network", e); }
    }

    private static InetAddress address(String s) throws IllegalArgumentException {
        int scope = s.indexOf('%');
        InetAddress a = InetAddresses.parseNumericAddress(scope < 0 ? s : s.substring(0, scope));
        if (scope < 0) return a;
        try {
            return java.net.Inet6Address.getByAddress(null, a.getAddress(), java.net.NetworkInterface.getByName(s.substring(scope + 1)));
        } catch (java.io.IOException e) { throw new IllegalArgumentException(e); }
    }

    private void update(String text) {
        int type = -1;
        boolean expensive = false;
        String interfaceName = "";
        LinkProperties link = new LinkProperties();
        List<InetAddress> gateways = new ArrayList<>();
        List<LinkAddress> addresses = new ArrayList<>();
        for (String line : text.split("\n")) {
            int space = line.indexOf(' ');
            if (space < 0) continue;
            String value = line.substring(space + 1);
            switch (line.substring(0, space)) {
                case "type":
                    type = value.equals("wifi") ? NetworkCapabilities.TRANSPORT_WIFI : value.equals("cellular") ? NetworkCapabilities.TRANSPORT_CELLULAR
                            : value.equals("ethernet") ? NetworkCapabilities.TRANSPORT_ETHERNET : -1;
                    break;
                case "interface": interfaceName = value; link.setInterfaceName(value); break;
                case "expensive": expensive = value.equals("1"); break;
                case "mtu": link.setMtu(Integer.parseInt(value)); break;
                case "dns": link.addDnsServer(address(value)); break;
                case "gateway": gateways.add(address(value)); break;
                case "address": {
                    int slash = value.indexOf('/');
                    addresses.add(new LinkAddress(address(value.substring(0, slash)), Integer.parseInt(value.substring(slash + 1))));
                    break;
                }
            }
        }
        boolean v4 = false, v6 = false;
        for (LinkAddress a : addresses) {
            link.addLinkAddress(a);
            link.addRoute(new RouteInfo(new IpPrefix(a.getAddress(), a.getPrefixLength()), null, interfaceName, RouteInfo.RTN_UNICAST));
            if (a.getAddress() instanceof Inet4Address) v4 = true; else if (!a.getAddress().isLinkLocalAddress()) v6 = true;
        }
        for (InetAddress g : gateways) {
            boolean four = g instanceof Inet4Address;
            link.addRoute(new RouteInfo(new IpPrefix(address(four ? "0.0.0.0" : "::"), 0), g, interfaceName, RouteInfo.RTN_UNICAST));
            if (four) v4 = false; else v6 = false;
        }
        // Cellular networks and tunnels have no gateway, but do lead everywhere.
        if (v4) link.addRoute(new RouteInfo(new IpPrefix(address("0.0.0.0"), 0), null, interfaceName, RouteInfo.RTN_UNICAST));
        if (v6) link.addRoute(new RouteInfo(new IpPrefix(address("::"), 0), null, interfaceName, RouteInfo.RTN_UNICAST));

        if (agent != null && (type != transport || !interfaceName.equals(name))) { agent.unregister(); agent = null; }
        transport = type; name = interfaceName;
        if (type < 0) return;

        NetworkCapabilities.Builder can = new NetworkCapabilities.Builder().addTransportType(type)
                .addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET).addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_RESTRICTED)
                .addCapability(NetworkCapabilities.NET_CAPABILITY_TRUSTED).addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)
                .addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_ROAMING).addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_CONGESTED)
                .addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_SUSPENDED).addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VCN_MANAGED)
                .setLinkDownstreamBandwidthKbps(type == NetworkCapabilities.TRANSPORT_CELLULAR ? 30000 : 200000)
                .setLinkUpstreamBandwidthKbps(type == NetworkCapabilities.TRANSPORT_CELLULAR ? 10000 : 100000);
        if (!expensive) can.addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED);
        if (agent != null) {
            agent.sendNetworkCapabilities(can.build());
            agent.sendLinkProperties(link);
            return;
        }
        if (provider == null) {
            provider = new NetworkProvider(getContext(), handler.getLooper(), TAG);
            getContext().getSystemService(android.net.ConnectivityManager.class).registerNetworkProvider(provider);
        }
        String legacy = type == NetworkCapabilities.TRANSPORT_WIFI ? "WIFI" : type == NetworkCapabilities.TRANSPORT_CELLULAR ? "MOBILE" : "Ethernet";
        NetworkAgentConfig config = new NetworkAgentConfig.Builder()
                .setLegacyType(type == NetworkCapabilities.TRANSPORT_WIFI ? 1 : type == NetworkCapabilities.TRANSPORT_CELLULAR ? 0 : 9)
                .setLegacyTypeName(legacy).build();
        agent = new NetworkAgent(getContext(), handler.getLooper(), TAG, can.build(), link, new NetworkScore.Builder().setLegacyInt(60).build(), config, provider) {
            @Override public void onValidationStatus(int status, android.net.Uri redirect) { Log.i(TAG, legacy + (status == 1 ? " reaches the internet" : " does not reach the internet")); }
        };
        agent.register();
        agent.markConnected();
        Log.i(TAG, "network: " + legacy + " on " + interfaceName);
    }
}
