// The network daemon. iOS does the networking: there are no routes, firewalls or
// address translations to set up, so whatever the framework asks for is done.
// What is real is the resolver, the same library that Android's netd loads.
#define LOG_TAG "ios-netd"
#include "hal.h"
#include <arpa/inet.h>
#include <dlfcn.h>
#include <ifaddrs.h>
#include <linux/bpf.h>
#include <net/if.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/system_properties.h>
#include <unistd.h>
#include <atomic>
#include <mutex>
#include <vector>
#include <android/binder_parcel_utils.h>
using std::string, std::vector;

static std::atomic<unsigned> default_network;

// ---- INetd ---------------------------------------------------------------------

// Numbers of the methods in INetd.aidl that have something to tell.
enum {
    IS_ALIVE = 1, REPLACE_UID_CHAIN = 2, DATA_SAVER = 3, GET_DEFAULT = 66, SET_DEFAULT = 67, CLEAR_DEFAULT = 68, CAN_PROTECT = 75,
    INTERFACE_LIST = 80, INTERFACE_CFG = 81, GET_OEM = 94, GET_VERSION = 16777215, GET_HASH = 16777214,
};
static void put(AParcel *out, const string &s) { AParcel_writeString(out, s.data(), s.size()); }
static void put(AParcel *out, const vector<string> &v) { AParcel_writeInt32(out, v.size()); for (auto &s : v) put(out, s); }

static binder_status_t call(AIBinder *, transaction_code_t code, const AParcel *in, AParcel *out) {
    if (!out) return STATUS_OK;
    AStatus *ok = AStatus_newOk();
    AParcel_writeStatusHeader(out, ok);
    AStatus_delete(ok);
    switch (code) {
        case IS_ALIVE: case REPLACE_UID_CHAIN: case DATA_SAVER: case CAN_PROTECT: return AParcel_writeBool(out, true);
        case GET_DEFAULT: return AParcel_writeInt32(out, default_network);
        case SET_DEFAULT: { int32_t n = 0; AParcel_readInt32(in, &n); default_network = n; return STATUS_OK; }
        case CLEAR_DEFAULT: default_network = 0; return STATUS_OK;
        case GET_VERSION: return AParcel_writeInt32(out, 18);
        case GET_HASH: put(out, string("c1bb4eac63bf70e3b1fc43f626693deafb43c5b0")); return STATUS_OK;
        case GET_OEM: return AParcel_writeStrongBinder(out, nullptr);
        case INTERFACE_LIST: {
            vector<string> names;
            if (struct if_nameindex *all = if_nameindex()) {
                for (auto *i = all; i->if_name; i++) names.push_back(i->if_name);
                if_freenameindex(all);
            }
            put(out, names);
            return STATUS_OK;
        }
        case INTERFACE_CFG: {
            string name;
            ndk::AParcel_readString(in, &name);
            string address = "0.0.0.0"; int prefix = 0; vector<string> flags = {"down"};
            ifaddrs *all = nullptr;
            getifaddrs(&all);
            for (ifaddrs *a = all; a; a = a->ifa_next) {
                if (name != a->ifa_name) continue;
                flags = {a->ifa_flags & IFF_UP ? "up" : "down"};
                if (a->ifa_flags & IFF_BROADCAST) flags.push_back("broadcast");
                if (a->ifa_flags & IFF_LOOPBACK) flags.push_back("loopback");
                if (a->ifa_flags & IFF_POINTOPOINT) flags.push_back("point-to-point");
                if (a->ifa_flags & IFF_RUNNING) flags.push_back("running");
                if (a->ifa_flags & IFF_MULTICAST) flags.push_back("multicast");
                if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET) continue;
                char text[INET_ADDRSTRLEN];
                address = inet_ntop(AF_INET, &((sockaddr_in *) a->ifa_addr)->sin_addr, text, sizeof text);
                prefix = a->ifa_netmask ? __builtin_popcount(((sockaddr_in *) a->ifa_netmask)->sin_addr.s_addr) : 32;
                break;
            }
            if (all) freeifaddrs(all);
            AParcel_writeInt32(out, 1);                        // not null
            const int32_t start = AParcel_getDataPosition(out);
            AParcel_writeInt32(out, 0);
            put(out, name); put(out, string("02:00:00:00:00:00")); put(out, address); AParcel_writeInt32(out, prefix); put(out, flags);
            const int32_t end = AParcel_getDataPosition(out);
            AParcel_setDataPosition(out, start); AParcel_writeInt32(out, end - start); AParcel_setDataPosition(out, end);
            return STATUS_OK;
        }
    }
    // False, zero, "", an empty list: the same bytes.
    for (int i = 0; i < 8; i++) AParcel_writeInt32(out, 0);
    return STATUS_OK;
}

// ---- the resolver ----------------------------------------------------------------

struct context { unsigned app_netid, app_mark, dns_netid, dns_mark; uid_t uid; unsigned flags; pid_t pid; };    // android_net_context
struct callbacks {                         // ResolverNetdCallbacks
    bool (*check_calling_permission)(const char *);
    void (*get_network_context)(unsigned, uid_t, context *);
    void (*log)(const char *);
    int (*tag_socket)(int, uint32_t, uid_t, pid_t);
    bool (*evaluate_domain_name)(const context &, const char *);
};
static void start_resolver() {
    static const callbacks all = {
        [](const char *) { return AIBinder_getCallingUid() < 10000 || AIBinder_getCallingUid() % 100000 == 1073; },
        [](unsigned net, uid_t uid, context *c) { if (!net) net = default_network; *c = {net, 0, net, 0, uid, 0, -1}; },
        [](const char *m) { LOG(DEBUG, "%s", m); },
        [](int, uint32_t, uid_t, pid_t) { return 0; },
        [](const context &, const char *) { return true; },
    };
    setenv("ANDROID_DNS_MODE", "local", 1);
    void *lib = dlopen("libnetd_resolv.so", RTLD_NOW);
    auto init = lib ? (bool (*)(const callbacks *)) dlsym(lib, "resolv_init") : nullptr;
    if (!init) LOG(ERROR, "no resolver: %s", dlerror());
    else if (!init(&all)) LOG(ERROR, "the resolver did not start");
}

// ---- maps ------------------------------------------------------------------------------

struct MapSpec { uint32_t type, key, value, entries, flags; const char *path; };
static const MapSpec maps[] = {
#include "bpf_maps.inc"
    {1, 8, 8, 1024, 0, "/sys/fs/bpf/map_gpuMem_gpu_mem_total_map"},    // libmeminfo reads GPU usage by device and pid
    {1, 8, 32, 512, 0, "/sys/fs/bpf/map_gpuWork_gpu_work_map"}, {2, 4, 8, 1, 0, "/sys/fs/bpf/map_gpuWork_gpu_work_global_data"},    // gpuservice does not live without
};
// Additional .android_maps records from Android 17's tethering module.
// Its NetworkStatsService opens these before system_server can finish booting.
static const MapSpec maps17[] = {
    {27, 0, 0, 4096, 0, "/sys/fs/bpf/netd_shared/map_netd_local_net_note_op_ringbuf"},
    {27, 0, 0, 8192, 0, "/sys/fs/bpf/netd_shared/map_netd_loopback_access_ringbuf"},
    {27, 0, 0, 32768, 0, "/sys/fs/bpf/netd_shared/map_netd_packet_trace_ringbuf"},
    {1, 4, 1024, 900, 1, "/sys/fs/bpf/netd_shared/map_netd_uid_permission_chunk_map"},
    {2, 4, 4, 1, 0, "/sys/fs/bpf/netd_shared/map_netd_netd_pid_map"},
    {11, 28, 1, 1000, 1, "/sys/fs/bpf/netd_shared/map_netd_local_net_uid_host_allowlist_map"},
    {2, 4, 1, 1, 0, "/sys/fs/bpf/netd_shared/map_netd_uid_migration_enabled_map"},
    {2, 4, 1, 1, 0, "/sys/fs/bpf/netd_shared/map_netd_permission_propagation_enabled_map"},
    {9, 4, 4, 100, 0, "/sys/fs/bpf/netd_shared/map_netd_local_net_note_op_cache_map"},
    {2, 4, 1, 1, 0, "/sys/fs/bpf/netd_shared/map_netd_local_net_note_op_enabled_map"},
    {2, 4, 8, 1, 0, "/sys/fs/bpf/netd_shared/map_netd_local_net_cache_generation_id_map"},
    {9, 12, 8, 100, 0, "/sys/fs/bpf/netd_shared/map_netd_loopback_access_cache_map"},
    {2, 4, 1, 1, 0, "/sys/fs/bpf/netd_shared/map_netd_loopback_access_metrics_enabled_map"},
    {2, 4, 1, 1, 0, "/sys/fs/bpf/netd_shared/map_netd_loopback_checks_enabled_map"},
    {2, 4, 4, 1, 0, "/sys/fs/bpf/netd_shared/map_netd_l4s_conn_counter"},
    {2, 4, 1, 1, 0, "/sys/fs/bpf/netd_shared/map_netd_l4s_accecn_enabled_map"},
};
static void make_maps() {
    auto create = [](const MapSpec &m) {
        bpf_attr a = {.map_type = m.type, .key_size = m.key, .value_size = m.value, .max_entries = m.entries, .map_flags = m.flags};
        strlcpy(a.map_name, strrchr(m.path, '/') + 1, sizeof a.map_name);
        const int fd = syscall(__NR_bpf, BPF_MAP_CREATE, &a, sizeof a);
        bpf_attr p = {};
        p.pathname = (uintptr_t) m.path; p.bpf_fd = fd;
        if (fd < 0 || syscall(__NR_bpf, BPF_OBJ_PIN, &p, sizeof p)) LOG(ERROR, "no map %s: %s", m.path, strerror(errno));
        if (fd >= 0) close(fd);
    };
    for (const auto &m : maps) create(m);
    char sdk[PROP_VALUE_MAX] = {};
    __system_property_get("ro.build.version.sdk", sdk);
    if (atoi(sdk) >= 37) for (const auto &m : maps17) create(m);
    __system_property_set("bpf.progs_loaded", "1");
}

void start_netd() {
    make_maps();
    AIBinder_Class *c = AIBinder_Class_define("android.net.INetd", [](void *) -> void * { return nullptr; }, [](void *) {}, call);
    if (AServiceManager_addService(AIBinder_new(c, nullptr), "netd")) LOG(ERROR, "netd was not registered");
    start_resolver();
}
