// PORT-ONLY (not in the original; checkpoint 132ln): the platform UDP socket behind LanSocket. Winsock2 on
// Windows, POSIX sockets elsewhere. Stands in for the original's socket layer (Socket_Construct 0x2F6CC8,
// RT UDP socket init 0x0030af68, Socket_WriteAddressed 0x2F5F20); see lan_socket.hpp and
// research/LAN_PLAY.md §5.2.
#include "lan_socket.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#ifndef SIO_UDP_CONNRESET  // mstcpip.h guards it by the target Windows version
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#ifndef __vita__
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/select.h>
#endif
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace omega::lan {

LanClock lan_steady_clock() {
    return [] {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    };
}

std::string lan_address_text(const LanAddress& address) {
    char text[32];
    std::snprintf(text, sizeof text, "%u.%u.%u.%u:%u", (address.ip >> 24) & 0xFFu, (address.ip >> 16) & 0xFFu,
                  (address.ip >> 8) & 0xFFu, address.ip & 0xFFu, static_cast<unsigned>(address.port));
    return text;
}

std::optional<std::uint32_t> lan_parse_ipv4(const std::string& text) {
    std::uint32_t ip = 0;
    std::size_t at = 0;
    for (int part = 0; part < 4; ++part) {
        if (part > 0) {
            if (at >= text.size() || text[at] != '.') return std::nullopt;
            ++at;
        }
        std::uint32_t value = 0;
        std::size_t digits = 0;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9' && digits < 3) {
            value = value * 10 + static_cast<std::uint32_t>(text[at] - '0');
            ++at;
            ++digits;
        }
        if (digits == 0 || value > 255) return std::nullopt;
        ip = (ip << 8) | value;
    }
    if (at != text.size()) return std::nullopt;
    return ip;
}

namespace {

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;

// WSAStartup once per process; the matching WSACleanup is left to process exit.
bool winsock_ready() {
    static std::once_flag once;
    static bool ready = false;
    std::call_once(once, [] {
        WSADATA data{};
        ready = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    });
    return ready;
}

void close_native(NativeSocket socket) { closesocket(socket); }
int last_error() { return WSAGetLastError(); }
// True when the socket is now non-blocking; `how` describes the call (the trace).
bool set_nonblocking_native(NativeSocket socket, std::string& how) {
    u_long nonblocking = 1;
    const int r = ioctlsocket(socket, FIONBIO, &nonblocking);
    how = "ioctlsocket(FIONBIO) " + std::to_string(r) + (r != 0 ? " (error " + std::to_string(last_error()) + ")" : "");
    return r == 0;
}
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;
bool winsock_ready() { return true; }
void close_native(NativeSocket socket) { ::close(socket); }
int last_error() { return errno; }
// True when F_GETFL reads O_NONBLOCK back after F_SETFL (as online_tcp's, 134p5n1). The PS5 runtime refuses the
// F_SETFL (hw, build 134p5n1: "F_GETFL 0x2, F_SETFL O_NONBLOCK -1 (errno 13), F_GETFL 0x6").
bool set_nonblocking_native(NativeSocket socket, std::string& how) {
    errno = 0;
    const int before = fcntl(socket, F_GETFL, 0);
    const int get_errno = errno;
    errno = 0;
    const int set = fcntl(socket, F_SETFL, (before < 0 ? 0 : before) | O_NONBLOCK);
    const int set_errno = errno;
    const int after = fcntl(socket, F_GETFL, 0);
    char text[160];
    std::snprintf(text, sizeof text, "fcntl F_GETFL 0x%x (errno %d), F_SETFL O_NONBLOCK %d (errno %d), F_GETFL 0x%x",
                  static_cast<unsigned>(before), get_errno, set, set_errno, static_cast<unsigned>(after));
    how = text;
    return set == 0 && after >= 0 && (after & O_NONBLOCK) != 0;
}
#endif

// PORT-ONLY (134p5n2): as online_tcp (134p5n1), MSG_DONTWAIT asks each call itself not to block, whatever the
// descriptor's O_NONBLOCK says. Winsock has no such flag (its sockets are made non-blocking by FIONBIO).
#if !defined(_WIN32) && !defined(__vita__) && defined(MSG_DONTWAIT)
constexpr int kDontWait = MSG_DONTWAIT;
#else
constexpr int kDontWait = 0;
#endif

// PORT-ONLY (134p5n2): the PS5 build never trusts the descriptor's non-blocking state (research/PS5.md); the other
// targets guard only a socket whose fcntl / ioctlsocket did not take. The Vita keeps the old rule (a socket that
// cannot be made non-blocking is not opened): its build has no select() guard here.
#ifdef OMEGA_PS5
constexpr bool kAlwaysGuard = true;
#else
constexpr bool kAlwaysGuard = false;
#endif
#ifdef __vita__
constexpr bool kCanGuard = false;
#else
constexpr bool kCanGuard = true;
#endif

LanSocketTrace g_trace = nullptr;
bool g_test_blocking = false;
constexpr unsigned kTracedEvents = 4;    // per socket: the first sends / receives
constexpr unsigned kTracedFailures = 8;  // per socket: the first failed sends / receives

// select() with no wait: is a recvfrom (read) / sendto (write) ready now? Errors count as ready, so the call that
// follows reports them.
bool ready_now(NativeSocket socket, bool write) {
#ifdef __vita__
    (void)socket;
    (void)write;
    return true;
#else
    fd_set set, failed;
    FD_ZERO(&set);
    FD_ZERO(&failed);
    FD_SET(socket, &set);
    FD_SET(socket, &failed);
    timeval tv{0, 0};
    const int n = ::select(static_cast<int>(socket + 1), write ? nullptr : &set, write ? &set : nullptr, &failed, &tv);
    return n != 0;
#endif
}

sockaddr_in to_sockaddr(const LanAddress& address) {
    sockaddr_in out{};
    out.sin_family = AF_INET;
    out.sin_port = htons(address.port);
    out.sin_addr.s_addr = htonl(address.ip);
    return out;
}

class UdpSocket final : public LanSocket {
public:
    explicit UdpSocket(std::uint32_t bind_ip) : bind_ip_(bind_ip) {}
    ~UdpSocket() override { close(); }

    bool open(std::uint16_t port, const LanSocketOptions& options) override {
        close();
        const std::string what = "UDP socket for " + lan_address_text(LanAddress{bind_ip_, port}) +
                                 (options.reuse_address ? " (reuse" : " (") + (options.broadcast ? " broadcast)" : ")");
        if (!winsock_ready()) {
            lan_trace(what + ": Winsock unavailable");
            return false;
        }
        socket_ = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (socket_ == kInvalidSocket) {
            lan_trace(what + ": socket() failed (error " + std::to_string(last_error()) + ")");
            return false;
        }
        std::string steps;
        auto option = [&](int name, const char* label) {
            int on = 1;
            const int r = setsockopt(socket_, SOL_SOCKET, name, reinterpret_cast<const char*>(&on), sizeof on);
            steps += std::string(label) + " " + std::to_string(r) +
                     (r != 0 ? " (error " + std::to_string(last_error()) + ")" : "") + ", ";
        };
        if (options.reuse_address) option(SO_REUSEADDR, "SO_REUSEADDR");
        if (options.broadcast) option(SO_BROADCAST, "SO_BROADCAST");
#ifdef _WIN32
        // A UDP send that draws an ICMP port-unreachable would otherwise fail the next recvfrom with
        // WSAECONNRESET; the LAN transport treats that peer as silent instead (its 5 s timeout).
        BOOL report = FALSE;
        DWORD returned = 0;
        WSAIoctl(socket_, SIO_UDP_CONNRESET, &report, sizeof report, nullptr, 0, &returned, nullptr, nullptr);
#endif
        // PORT-ONLY (134p5n2): a socket that stays blocking is no longer an open failure (the PS5 refuses F_SETFL
        // O_NONBLOCK with EACCES, so no LAN / online game could be hosted: hw, 134p5n1's build, "create game ...
        // error 50"). Every recvfrom / sendto on it then waits for a zero-timeout select() to report it ready.
        std::string how;
        bool nonblocking = false;
        if (g_test_blocking) how = "left blocking (test)";
        else nonblocking = set_nonblocking_native(socket_, how);
        if (!nonblocking && !kCanGuard) {
            lan_trace(what + ": " + steps + how + ": NOT non-blocking (no select() guard on this target): closed");
            close();
            return false;
        }
        guard_ = !nonblocking || kAlwaysGuard;
        steps += how + (nonblocking ? ": non-blocking" : ": NOT non-blocking") +
                 (guard_ ? ", reads and writes wait for select()" : "") +
                 (kDontWait ? ", MSG_DONTWAIT on each call" : "") + ", ";
        sockaddr_in local = to_sockaddr(LanAddress{bind_ip_, port});  // INADDR_ANY unless a bind address is given
        if (::bind(socket_, reinterpret_cast<const sockaddr*>(&local), sizeof local) != 0) {
            lan_trace(what + ": " + steps + "bind failed (error " + std::to_string(last_error()) + ")");
            close();
            return false;
        }
        sockaddr_in bound{};
#ifdef _WIN32
        int length = sizeof bound;
#else
        socklen_t length = sizeof bound;
#endif
        const int named = getsockname(socket_, reinterpret_cast<sockaddr*>(&bound), &length);
        if (named == 0) port_ = ntohs(bound.sin_port);
        lan_trace(what + ": " + steps + "bind 0, getsockname " + std::to_string(named) +
                  (named != 0 ? " (error " + std::to_string(last_error()) + ")" : "") + " -> port " +
                  std::to_string(port_));
        return true;
    }

    void close() override {
        if (socket_ != kInvalidSocket) close_native(socket_);
        socket_ = kInvalidSocket;
        port_ = 0;
        guard_ = false;
        sends_traced_ = receives_traced_ = failures_traced_ = 0;
    }

    bool is_open() const override { return socket_ != kInvalidSocket; }
    std::uint16_t local_port() const override { return port_; }

    bool send_to(const LanAddress& to, std::span<const std::uint8_t> bytes) override {
        if (!is_open()) return false;
        // A blocking socket with a full send buffer would wait in sendto: the datagram counts as lost instead.
        if (guard_ && !ready_now(socket_, true)) {
            trace_failure("sendto " + lan_address_text(to) + ": select reports the socket not writable (dropped)");
            return false;
        }
        const sockaddr_in address = to_sockaddr(to);
#ifdef _WIN32
        const int sent = ::sendto(socket_, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()),
                                  0, reinterpret_cast<const sockaddr*>(&address), sizeof address);
#else
        const ssize_t sent = ::sendto(socket_, bytes.data(), bytes.size(), kDontWait,
                                      reinterpret_cast<const sockaddr*>(&address), sizeof address);
#endif
        const int error = sent < 0 ? last_error() : 0;
        const bool ok = sent >= 0 && static_cast<std::size_t>(sent) == bytes.size();
        if (!ok) {
            trace_failure("sendto " + lan_address_text(to) + " (" + std::to_string(bytes.size()) + " bytes): " +
                          std::to_string(static_cast<long long>(sent)) + " (error " + std::to_string(error) + ")");
        } else if (g_trace && sends_traced_ < kTracedEvents) {
            ++sends_traced_;
            lan_trace("port " + std::to_string(port_) + ": sent " + std::to_string(bytes.size()) + " bytes to " +
                      lan_address_text(to));
        }
        return ok;
    }

    std::optional<std::size_t> receive_from(LanAddress& from, std::span<std::uint8_t> buffer) override {
        if (!is_open()) return std::nullopt;
        for (int attempt = 0; attempt < 64; ++attempt) {
            // 134p5n2: a socket that may be blocking is read only when select() reports a datagram (or an error).
            if (guard_ && !ready_now(socket_, false)) return std::nullopt;
            sockaddr_in address{};
#ifdef _WIN32
            int length = sizeof address;
            const int received = ::recvfrom(socket_, reinterpret_cast<char*>(buffer.data()),
                                            static_cast<int>(buffer.size()), 0,
                                            reinterpret_cast<sockaddr*>(&address), &length);
            if (received < 0) {
                const int error = WSAGetLastError();
                // A truncated datagram (WSAEMSGSIZE) still filled the buffer; report it at the buffer size.
                if (error == WSAEMSGSIZE) {
                    from = LanAddress{ntohl(address.sin_addr.s_addr), ntohs(address.sin_port)};
                    return buffer.size();
                }
                if (error == WSAECONNRESET) continue;
                if (error != WSAEWOULDBLOCK) trace_failure("recvfrom: error " + std::to_string(error));
                return std::nullopt;
            }
#else
            socklen_t length = sizeof address;
            const ssize_t received = ::recvfrom(socket_, buffer.data(), buffer.size(), kDontWait,
                                                reinterpret_cast<sockaddr*>(&address), &length);
            if (received < 0) {
                // EAGAIN / EWOULDBLOCK: nothing pending. ECONNREFUSED: an earlier send drew an ICMP
                // port-unreachable; skip it as Windows does with SIO_UDP_CONNRESET off.
                if (errno == EINTR || errno == ECONNREFUSED) continue;
                if (errno != EAGAIN && errno != EWOULDBLOCK) trace_failure("recvfrom: errno " + std::to_string(errno));
                return std::nullopt;
            }
#endif
            from = LanAddress{ntohl(address.sin_addr.s_addr), ntohs(address.sin_port)};
            if (g_trace && receives_traced_ < kTracedEvents) {
                ++receives_traced_;
                lan_trace("port " + std::to_string(port_) + ": received " + std::to_string(received) + " bytes from " +
                          lan_address_text(from));
            }
            return static_cast<std::size_t>(received);
        }
        return std::nullopt;
    }

    std::vector<LanAddress> broadcast_targets(std::uint16_t port) const override {
        // A socket bound to one address (127.0.0.1) reaches no broadcast domain.
        if (bind_ip_ != 0) return {};
        std::vector<LanAddress> targets{LanAddress{kLanBroadcastIp, port}};
        auto add = [&](std::uint32_t ip) {
            if (ip == 0 || ip == kLanBroadcastIp) return;
            for (const LanAddress& existing : targets)
                if (existing.ip == ip) return;
            targets.push_back(LanAddress{ip, port});
        };
#ifdef _WIN32
        if (!is_open()) return targets;
        INTERFACE_INFO interfaces[32]{};
        DWORD returned = 0;
        if (WSAIoctl(socket_, SIO_GET_INTERFACE_LIST, nullptr, 0, interfaces, sizeof interfaces, &returned, nullptr,
                     nullptr) == 0) {
            const std::size_t count = returned / sizeof(INTERFACE_INFO);
            for (std::size_t i = 0; i < count; ++i) {
                const INTERFACE_INFO& info = interfaces[i];
                if (!(info.iiFlags & IFF_UP) || (info.iiFlags & IFF_LOOPBACK) || !(info.iiFlags & IFF_BROADCAST))
                    continue;
                const std::uint32_t ip = ntohl(info.iiAddress.AddressIn.sin_addr.s_addr);
                const std::uint32_t mask = ntohl(info.iiNetmask.AddressIn.sin_addr.s_addr);
                add(ip | ~mask);
            }
        }
#elif defined(__vita__)
        // Port-only: the Vita's newlib has no getifaddrs; the limited broadcast above reaches the Wi-Fi subnet.
        (void)add;
#else
        ifaddrs* list = nullptr;
        if (getifaddrs(&list) == 0) {
            for (const ifaddrs* entry = list; entry != nullptr; entry = entry->ifa_next) {
                if (entry->ifa_addr == nullptr || entry->ifa_addr->sa_family != AF_INET) continue;
                if (!(entry->ifa_flags & IFF_UP) || (entry->ifa_flags & IFF_LOOPBACK) ||
                    !(entry->ifa_flags & IFF_BROADCAST) || entry->ifa_broadaddr == nullptr)
                    continue;
                sockaddr_in broadcast{};
                std::memcpy(&broadcast, entry->ifa_broadaddr, sizeof broadcast);
                add(ntohl(broadcast.sin_addr.s_addr));
            }
            freeifaddrs(list);
        }
#endif
        return targets;
    }

    bool guarded() const override { return guard_; }

private:
    // 134p5n2: the first few failed sends / receives of this socket go to the trace (with the platform error).
    void trace_failure(const std::string& line) {
        if (!g_trace || failures_traced_ >= kTracedFailures) return;
        ++failures_traced_;
        lan_trace("port " + std::to_string(port_) + ": " + line);
    }

    std::uint32_t bind_ip_ = 0;
    NativeSocket socket_ = kInvalidSocket;
    std::uint16_t port_ = 0;
    bool guard_ = false;  // 134p5n2: the socket may be blocking: each recvfrom / sendto waits for select() first
    unsigned sends_traced_ = 0, receives_traced_ = 0, failures_traced_ = 0;
};

}  // namespace

void set_lan_trace(LanSocketTrace trace) { g_trace = trace; }
bool lan_tracing() { return g_trace != nullptr; }
void lan_trace(const std::string& line) {
    if (g_trace) g_trace(line);
}
void set_lan_blocking_sockets_for_test(bool on) { g_test_blocking = on; }

std::unique_ptr<LanSocket> make_udp_socket(std::uint32_t bind_ip) { return std::make_unique<UdpSocket>(bind_ip); }

LanSocketFactory lan_udp_socket_factory(std::uint32_t bind_ip) {
    return [bind_ip] { return make_udp_socket(bind_ip); };
}

}  // namespace omega::lan
