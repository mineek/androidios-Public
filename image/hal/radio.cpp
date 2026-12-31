#define LOG_TAG "ios-radio"
#include "hal.h"
#include <aidl/vendor/samsung/hardware/bluetooth/BnSehBluetooth.h>
#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

using ndk::ScopedAStatus;

// One UI's Bluetooth manager waits for its controller settings service even
// with Bluetooth off. There is no controller or persistent state in the guest.
class SamsungBluetooth : public aidl::vendor::samsung::hardware::bluetooth::BnSehBluetooth {
    ScopedAStatus writeFile(int8_t, const std::string&, bool *ok) override { *ok = false; return ScopedAStatus::ok(); }
    ScopedAStatus readFile(int8_t, std::string *out) override { out->clear(); return ScopedAStatus::ok(); }
    ScopedAStatus setProperty(int8_t, const std::string&, bool *ok) override { *ok = false; return ScopedAStatus::ok(); }
    ScopedAStatus getProperty(int8_t, std::string *out) override { out->clear(); return ScopedAStatus::ok(); }
};

// Samsung's diagnostics and geofencing apps connect to this guest-local
// socket on their main thread, retrying longer than Android's startup limit.
// RIL frames have a big-endian size followed by a native-endian Parcel.
// Return RADIO_NOT_AVAILABLE for every request, echoing only its serial.
struct RadioClient {
    uint32_t header[3];
    size_t used = 0, remaining = 0;

    bool receive(int fd) {
        char discard[1024];
        ssize_t n = remaining ? recv(fd, discard, std::min(sizeof discard, remaining), 0)
                              : recv(fd, (char *)header + used, sizeof header - used, 0);
        if (n < 0) return errno == EAGAIN || errno == EINTR;
        if (!n) return false;
        if (remaining) remaining -= n;
        else {
            used += n;
            if (used < sizeof header) return true;
            uint32_t size = ntohl(header[0]);
            if (size < 8 || size > 8192) return false;
            remaining = size - 8;
        }
        if (remaining) return true;
        used = 0;
        const uint32_t reply[] = {htonl(12), 0, header[2], 1};
        return send(fd, reply, sizeof reply, MSG_NOSIGNAL) == sizeof reply;
    }
};

static void offline_modem() {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path + 1, "Multiclient");
    int server = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (server < 0 || bind(server, (sockaddr *)&addr, offsetof(sockaddr_un, sun_path) + sizeof("Multiclient")) || listen(server, 8)) {
        LOG(ERROR, "Cannot start offline modem: %s", strerror(errno));
        if (server >= 0) close(server);
        return;
    }
    constexpr int limit = 16;
    pollfd sockets[limit + 1];
    RadioClient clients[limit];
    for (auto &s : sockets) s = {-1, POLLIN, 0};
    sockets[limit].fd = server;
    for (;;) {
        if (poll(sockets, limit + 1, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int free_slot = -1;
        for (int i = 0; i < limit; ++i) {
            auto &s = sockets[i];
            if (s.revents && (!(s.revents & POLLIN) || !clients[i].receive(s.fd))) {
                close(s.fd);
                s.fd = -1;
            }
            if (s.fd == -1) free_slot = i;
        }
        if (sockets[limit].revents & POLLIN) {
            int fd = accept4(server, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (fd < 0) {
                if (errno == EAGAIN || errno == EINTR || errno == ECONNABORTED) continue;
                LOG(ERROR, "Cannot accept modem client: %s", strerror(errno));
                break;
            }
            if (free_slot < 0) { close(fd); continue; }
            clients[free_slot] = {};
            sockets[free_slot].fd = fd;
        }
    }
    for (auto &s : sockets) if (s.fd >= 0) close(s.fd);
}

void start_radio() {
    if (access("/system/etc/floating_feature.xml", F_OK)) return;
    serve<SamsungBluetooth>();
    std::thread(offline_modem).detach();
}
