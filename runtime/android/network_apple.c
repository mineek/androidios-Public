// What Network.framework says, for network.c. Apart, because its headers and the kernel's do not go together.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "android/network_apple.h"

#include <Network/Network.h>
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <resolv.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

struct text { char s[NETWORK_TEXT]; size_t n; };
static void line(struct text *t, const char *format, ...) {
    va_list args;
    va_start(args, format);
    const int n = vsnprintf(t->s + t->n, sizeof t->s - t->n, format, args);
    va_end(args);
    if (n > 0 && t->n + n < sizeof t->s) t->n += n; else t->s[t->n] = 0;       // whole lines only
}

static int bits(const uint8_t *mask, size_t size) {
    int n = 0;
    for (size_t i = 0; i < size; i++) n += __builtin_popcount(mask[i]);
    return n;
}
static void addresses(struct text *t, const char *name) {
    struct ifaddrs *all, *a;
    if (getifaddrs(&all)) return;
    for (a = all; a; a = a->ifa_next) {
        char s[INET6_ADDRSTRLEN];
        if (!a->ifa_addr || !a->ifa_netmask || strcmp(a->ifa_name, name)) continue;
        if (a->ifa_addr->sa_family == AF_INET)
            line(t, "address %s/%d\n", inet_ntop(AF_INET, &((struct sockaddr_in *) a->ifa_addr)->sin_addr, s, sizeof s),
                bits((uint8_t *) &((struct sockaddr_in *) a->ifa_netmask)->sin_addr, 4));
        else if (a->ifa_addr->sa_family == AF_INET6) {
            struct in6_addr in = ((struct sockaddr_in6 *) a->ifa_addr)->sin6_addr;
            if (IN6_IS_ADDR_LINKLOCAL(&in)) in.s6_addr[2] = in.s6_addr[3] = 0;  // Darwin keeps the scope there
            line(t, "address %s/%d\n", inet_ntop(AF_INET6, &in, s, sizeof s), bits((uint8_t *) &((struct sockaddr_in6 *) a->ifa_netmask)->sin6_addr, 16));
        }
    }
    freeifaddrs(all);
    struct ifreq r = {0};
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    strlcpy(r.ifr_name, name, sizeof r.ifr_name);
    if (s >= 0 && !ioctl(s, SIOCGIFMTU, &r)) line(t, "mtu %d\n", r.ifr_mtu);
    if (s >= 0) close(s);
}
static void servers(struct text *t) {
    struct __res_state state = {0};
    union res_sockaddr_union at[MAXNS];
    if (res_ninit(&state)) return;
    const int n = res_getservers(&state, at, MAXNS);
    for (int i = 0; i < n; i++) {
        char s[INET6_ADDRSTRLEN], scope[IF_NAMESIZE] = "";
        if (at[i].sin.sin_family == AF_INET) line(t, "dns %s\n", inet_ntop(AF_INET, &at[i].sin.sin_addr, s, sizeof s));
        else if (at[i].sin6.sin6_family == AF_INET6) {
            struct in6_addr in = at[i].sin6.sin6_addr;
            if (IN6_IS_ADDR_LINKLOCAL(&in)) {
                if (!at[i].sin6.sin6_scope_id || !if_indextoname(at[i].sin6.sin6_scope_id, scope)) continue;
                in.s6_addr[2] = in.s6_addr[3] = 0;
            }
            line(t, "dns %s%s%s\n", inet_ntop(AF_INET6, &in, s, sizeof s), *scope ? "%" : "", scope);
        }
    }
    res_ndestroy(&state);
}

static void update(nw_path_t path) {
    struct text *t = calloc(1, sizeof *t);
    if (!t) return;
    const nw_path_status_t status = nw_path_get_status(path);
    if (status != nw_path_status_satisfied && status != nw_path_status_satisfiable) line(t, "type none\n");
    else {
        char name[IF_NAMESIZE] = "", *const to = name;
        nw_path_enumerate_interfaces(path, ^bool(nw_interface_t i) {           // the one it prefers comes first
            strlcpy(to, nw_interface_get_name(i), IF_NAMESIZE);
            return false;
        });
        line(t, "type %s\n", nw_path_uses_interface_type(path, nw_interface_type_wifi) ? "wifi" :
            nw_path_uses_interface_type(path, nw_interface_type_cellular) ? "cellular" : "ethernet");
        line(t, "interface %s\n", name);
        line(t, "expensive %d\n", nw_path_is_expensive(path));
        addresses(t, name);
        nw_path_enumerate_gateways(path, ^bool(nw_endpoint_t gateway) {
            const struct sockaddr *a = nw_endpoint_get_type(gateway) == nw_endpoint_type_address ? nw_endpoint_get_address(gateway) : NULL;
            char s[INET6_ADDRSTRLEN];
            if (a && a->sa_family == AF_INET) line(t, "gateway %s\n", inet_ntop(AF_INET, &((struct sockaddr_in *) a)->sin_addr, s, sizeof s));
            if (a && a->sa_family == AF_INET6) {
                struct in6_addr in = ((struct sockaddr_in6 *) a)->sin6_addr;
                if (IN6_IS_ADDR_LINKLOCAL(&in)) in.s6_addr[2] = in.s6_addr[3] = 0;
                line(t, "gateway %s\n", inet_ntop(AF_INET6, &in, s, sizeof s));
            }
            return true;
        });
        servers(t);
    }
    network_changed(t->s);
    free(t);
}
void network_start(void) {
    nw_path_monitor_t monitor = nw_path_monitor_create();
    nw_path_monitor_set_queue(monitor, dispatch_queue_create("network", DISPATCH_QUEUE_SERIAL));
    nw_path_monitor_set_update_handler(monitor, ^(nw_path_t path) { update(path); });
    nw_path_monitor_start(monitor);        // for as long as the app lives
}
