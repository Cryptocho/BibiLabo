#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <mutex>
#include <poll.h>
#include <string>
#include <string_view>
#include <thread>
#include <limits>

#include <arpa/inet.h>
#include <fcntl.h>
#include <linux/sockios.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

namespace {

constexpr std::size_t kPrefaceSize = 71;
constexpr char kMagicV1[] = "BBL1";
constexpr char kMagicV2[] = "BBL2";
constexpr char kStatsMagic[] = "BBS1";
constexpr std::size_t kBufferSize = 64U * 1024U;
// Fixed BBS1 reply: header, two lanes of socket/forwarding metrics, then CPU ms total.
constexpr std::size_t kStatsReplySize = 109U;
constexpr int kAdmissionTimeoutMs = 3000;
constexpr int kPendingTimeoutMs = 30000;
constexpr int kReplyTimeoutMs = 1000;

volatile std::sig_atomic_t g_stopping = 0;

void onSignal(int)
{
    g_stopping = 1;
}

bool validHex(std::string_view value)
{
    if (value.size() != 64)
        return false;
    for (char c : value) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')
              || (c >= 'A' && c <= 'F')))
            return false;
    }
    return true;
}

std::string lowercase(std::string value)
{
    for (char &c : value) {
        if (c >= 'A' && c <= 'F')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return value;
}

void closeSocket(int &fd)
{
    if (fd >= 0) {
        ::shutdown(fd, SHUT_RDWR);
        ::close(fd);
        fd = -1;
    }
}

bool readPreface(int fd, std::array<unsigned char, kPrefaceSize> &preface)
{
    std::size_t received = 0;
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(kAdmissionTimeoutMs);
    while (received < preface.size() && !g_stopping) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
            return false;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - now).count();
        pollfd pfd{fd, POLLIN, 0};
        const int result = ::poll(&pfd, 1, static_cast<int>(std::max<std::int64_t>(1, remaining)));
        if (result == 0)
            return false;
        if (result < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (pfd.revents & (POLLERR | POLLNVAL))
            return false;
        if (!(pfd.revents & POLLIN)) {
            if (pfd.revents & POLLHUP)
                return false;
            continue;
        }
        const ssize_t count = ::recv(fd, preface.data() + received, preface.size() - received, 0);
        if (count > 0) {
            received += static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        return false;
    }
    return received == preface.size();
}

enum class AdmissionResult { Accepted, Malformed, Denied };

AdmissionResult validateAdmission(const std::array<unsigned char, kPrefaceSize> &preface,
                                  const std::string &expectedToken, int &lane, int &side,
                                  bool &version2)
{
    if (std::memcmp(preface.data(), kMagicV1, 4) == 0)
        version2 = false;
    else if (std::memcmp(preface.data(), kMagicV2, 4) == 0)
        version2 = true;
    else
        return AdmissionResult::Malformed;
    if (preface[4] != 1 || preface[5] > 1 || preface[6] > 1)
        return AdmissionResult::Malformed;
    lane = preface[5];
    side = preface[6];
    const auto *token = reinterpret_cast<const char *>(preface.data() + 7);
    const std::string_view presented(token, 64);
    if (!validHex(presented))
        return AdmissionResult::Denied;
    unsigned int difference = 0;
    for (std::size_t index = 0; index < presented.size(); ++index) {
        char value = presented[index];
        if (value >= 'A' && value <= 'F')
            value = static_cast<char>(value - 'A' + 'a');
        difference |= static_cast<unsigned int>(
            static_cast<unsigned char>(value) ^ static_cast<unsigned char>(expectedToken[index]));
    }
    if (difference != 0)
        return AdmissionResult::Denied;
    return AdmissionResult::Accepted;
}

bool validateStatsRequest(const std::array<unsigned char, kPrefaceSize> &preface,
                          const std::string &expectedToken, int &side)
{
    if (std::memcmp(preface.data(), kStatsMagic, 4) != 0
        || preface[4] != 1 || preface[5] != 0 || preface[6] > 1)
        return false;
    const auto *token = reinterpret_cast<const char *>(preface.data() + 7);
    const std::string_view presented(token, 64);
    if (!validHex(presented))
        return false;
    unsigned int difference = 0;
    for (std::size_t index = 0; index < presented.size(); ++index) {
        char value = presented[index];
        if (value >= 'A' && value <= 'F')
            value = static_cast<char>(value - 'A' + 'a');
        difference |= static_cast<unsigned int>(
            static_cast<unsigned char>(value) ^ static_cast<unsigned char>(expectedToken[index]));
    }
    if (difference != 0)
        return false;
    side = preface[6];
    return true;
}

bool sendReply(int fd, char reply)
{
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(kReplyTimeoutMs);
    while (!g_stopping) {
        const ssize_t count = ::send(fd, &reply, 1, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (count == 1)
            return true;
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
            return false;

        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
            return false;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - now).count();
        pollfd pfd{fd, POLLOUT, 0};
        const int result = ::poll(&pfd, 1,
                                  static_cast<int>(std::max<std::int64_t>(1, remaining)));
        if (result <= 0) {
            if (result < 0 && errno == EINTR)
                continue;
            return false;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
            return false;
    }
    return false;
}

void enableKeepalive(int fd)
{
    int enabled = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &enabled, sizeof(enabled));
#ifdef TCP_KEEPIDLE
    int idleSeconds = 15;
    ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idleSeconds, sizeof(idleSeconds));
#endif
#ifdef TCP_KEEPINTVL
    int intervalSeconds = 5;
    ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intervalSeconds, sizeof(intervalSeconds));
#endif
#ifdef TCP_KEEPCNT
    int probeCount = 3;
    ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &probeCount, sizeof(probeCount));
#endif
}

bool pendingDisconnected(int fd)
{
    short events = POLLIN;
#ifdef POLLRDHUP
    events = static_cast<short>(events | POLLRDHUP);
#endif
    pollfd pfd{fd, events, 0};
    const int result = ::poll(&pfd, 1, 0);
    if (result < 0)
        return errno != EINTR;
    if (result == 0)
        return false;
    short closedEvents = POLLERR | POLLHUP | POLLNVAL;
#ifdef POLLRDHUP
    closedEvents = static_cast<short>(closedEvents | POLLRDHUP);
#endif
    if (pfd.revents & closedEvents)
        return true;
    if (!(pfd.revents & POLLIN))
        return false;

    unsigned char byte = 0;
    const ssize_t count = ::recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
    if (count == 0)
        return true;
    return count < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK;
}

struct ByteQueue {
    std::array<unsigned char, kBufferSize> data{};
    std::size_t head = 0;
    std::size_t size = 0;

    std::size_t freeSpace() const { return data.size() - size; }

    std::size_t readSpan() const
    {
        const std::size_t tail = (head + size) % data.size();
        return std::min(freeSpace(), data.size() - tail);
    }

    unsigned char *readPointer()
    {
        const std::size_t tail = (head + size) % data.size();
        return data.data() + tail;
    }

    std::size_t writeSpan() const { return std::min(size, data.size() - head); }
    const unsigned char *writePointer() const { return data.data() + head; }

    void added(std::size_t amount) { size += amount; }

    void consumed(std::size_t amount)
    {
        head = (head + amount) % data.size();
        size -= amount;
    }
};

struct TcpMetrics {
    bool rttAvailable = false;
    bool retransAvailable = false;
    bool sendQueueAvailable = false;
    std::uint32_t rttMs = 0;
    std::uint32_t retransmissions = 0;
    std::uint32_t sendQueueBytes = 0;
    std::uint32_t forwardQueueBytes = 0;
};

struct RelayStats {
    std::array<std::array<TcpMetrics, 2>, 2> tcp{};
    // [lane][0] is A→B, [lane][1] is B→A; reset only when a new pair starts.
    std::array<std::array<std::uint64_t, 2>, 2> forwarded{};
};

TcpMetrics sampleTcpMetrics(int fd)
{
    TcpMetrics metrics;
    tcp_info info{};
    socklen_t infoLength = sizeof(info);
    if (::getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &infoLength) == 0) {
        metrics.rttAvailable = true;
        metrics.retransAvailable = true;
        metrics.rttMs = (info.tcpi_rtt + 500U) / 1000U;
        metrics.retransmissions = info.tcpi_total_retrans;
    }
    int queued = 0;
    if (::ioctl(fd, SIOCOUTQ, &queued) == 0 && queued >= 0) {
        metrics.sendQueueAvailable = true;
        metrics.sendQueueBytes = static_cast<std::uint32_t>(queued);
    }
    return metrics;
}

void putU32(std::array<unsigned char, kStatsReplySize> &reply, std::size_t &offset,
            std::uint32_t value)
{
    reply[offset++] = static_cast<unsigned char>((value >> 24U) & 0xffU);
    reply[offset++] = static_cast<unsigned char>((value >> 16U) & 0xffU);
    reply[offset++] = static_cast<unsigned char>((value >> 8U) & 0xffU);
    reply[offset++] = static_cast<unsigned char>(value & 0xffU);
}

void putU64(std::array<unsigned char, kStatsReplySize> &reply, std::size_t &offset,
            std::uint64_t value)
{
    for (int shift = 56; shift >= 0; shift -= 8)
        reply[offset++] = static_cast<unsigned char>((value >> shift) & 0xffU);
}

std::uint64_t processCpuMilliseconds()
{
    timespec cpuTime{};
    if (::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpuTime) != 0)
        return 0;
    return static_cast<std::uint64_t>(cpuTime.tv_sec) * 1000U
        + static_cast<std::uint64_t>(cpuTime.tv_nsec / 1000000L);
}

bool sendStatsReply(int fd, RelayStats &stats, std::mutex &stateMutex)
{
    std::array<unsigned char, kStatsReplySize> reply{};
    std::memcpy(reply.data(), kStatsMagic, 4);
    reply[4] = 1;
    std::size_t offset = 5;
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        for (int lane = 0; lane < 2; ++lane) {
            for (int endpoint = 0; endpoint < 2; ++endpoint) {
                const TcpMetrics &metrics = stats.tcp[lane][endpoint];
                putU32(reply, offset, metrics.rttAvailable
                    ? metrics.rttMs : std::numeric_limits<std::uint32_t>::max());
                putU32(reply, offset, metrics.retransAvailable
                    ? std::min(metrics.retransmissions,
                               std::numeric_limits<std::uint32_t>::max() - 1U)
                    : std::numeric_limits<std::uint32_t>::max());
                putU32(reply, offset, metrics.sendQueueAvailable
                    ? metrics.sendQueueBytes : std::numeric_limits<std::uint32_t>::max());
                putU32(reply, offset, metrics.forwardQueueBytes);
            }
            for (int direction = 0; direction < 2; ++direction) {
                putU64(reply, offset, stats.forwarded[lane][direction]);
            }
        }
    }
    putU64(reply, offset, processCpuMilliseconds());
    if (offset != reply.size())
        return false;

    std::size_t sent = 0;
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(kReplyTimeoutMs);
    while (sent < reply.size() && !g_stopping) {
        const ssize_t count = ::send(fd, reply.data() + sent, reply.size() - sent,
                                     MSG_NOSIGNAL | MSG_DONTWAIT);
        if (count > 0) {
            sent += static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
            return false;
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
            return false;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - now).count();
        pollfd pfd{fd, POLLOUT, 0};
        const int result = ::poll(&pfd, 1,
                                  static_cast<int>(std::max<std::int64_t>(1, remaining)));
        if (result <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)))
            return false;
    }
    return sent == reply.size();
}

bool makeNonblocking(int fd)
{
    const int flags = ::fcntl(fd, F_GETFL, 0);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

void forwardPair(int first, int second, int lane, bool firstV2, bool secondV2,
                 std::array<bool, 2> &busy, std::mutex &stateMutex, RelayStats &stats)
{
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        stats.tcp[lane] = {};
        stats.forwarded[lane] = {};
    }
    if ((firstV2 && !sendReply(first, 'P')) || (secondV2 && !sendReply(second, 'P'))) {
        closeSocket(first);
        closeSocket(second);
        std::lock_guard<std::mutex> lock(stateMutex);
        stats.tcp[lane] = {};
        busy[lane] = false;
        return;
    }

    ByteQueue firstToSecond;
    ByteQueue secondToFirst;
    bool open = true;
    auto nextSample = std::chrono::steady_clock::now();
    while (open && !g_stopping) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= nextSample) {
            TcpMetrics firstMetrics = sampleTcpMetrics(first);
            TcpMetrics secondMetrics = sampleTcpMetrics(second);
            // Each forward queue is named for its destination endpoint.
            firstMetrics.forwardQueueBytes = static_cast<std::uint32_t>(secondToFirst.size);
            secondMetrics.forwardQueueBytes = static_cast<std::uint32_t>(firstToSecond.size);
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                stats.tcp[lane][0] = firstMetrics;
                stats.tcp[lane][1] = secondMetrics;
            }
            nextSample = now + std::chrono::seconds(1);
        }
        pollfd descriptors[2]{};
        descriptors[0].fd = first;
        descriptors[0].events = (firstToSecond.freeSpace() > 0 ? POLLIN : 0)
            | (secondToFirst.size > 0 ? POLLOUT : 0);
        descriptors[1].fd = second;
        descriptors[1].events = (secondToFirst.freeSpace() > 0 ? POLLIN : 0)
            | (firstToSecond.size > 0 ? POLLOUT : 0);
        const int result = ::poll(descriptors, 2, 500);
        if (result < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (result == 0)
            continue;
        if ((descriptors[0].revents | descriptors[1].revents)
            & (POLLERR | POLLHUP | POLLNVAL))
            break;

        if (descriptors[0].revents & POLLIN) {
            const std::size_t span = firstToSecond.readSpan();
            const ssize_t count = ::recv(first, firstToSecond.readPointer(), span, 0);
            if (count > 0)
                firstToSecond.added(static_cast<std::size_t>(count));
            else if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                open = false;
        }
        if (descriptors[1].revents & POLLIN) {
            const std::size_t span = secondToFirst.readSpan();
            const ssize_t count = ::recv(second, secondToFirst.readPointer(), span, 0);
            if (count > 0)
                secondToFirst.added(static_cast<std::size_t>(count));
            else if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                open = false;
        }
        if (descriptors[0].revents & POLLOUT) {
            const ssize_t count = ::send(first, secondToFirst.writePointer(),
                                         secondToFirst.writeSpan(), MSG_NOSIGNAL);
            if (count > 0) {
                secondToFirst.consumed(static_cast<std::size_t>(count));
                std::lock_guard<std::mutex> lock(stateMutex);
                stats.forwarded[lane][1] += static_cast<std::uint64_t>(count);
            } else if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                open = false;
        }
        if (descriptors[1].revents & POLLOUT) {
            const ssize_t count = ::send(second, firstToSecond.writePointer(),
                                         firstToSecond.writeSpan(), MSG_NOSIGNAL);
            if (count > 0) {
                firstToSecond.consumed(static_cast<std::size_t>(count));
                std::lock_guard<std::mutex> lock(stateMutex);
                stats.forwarded[lane][0] += static_cast<std::uint64_t>(count);
            } else if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                open = false;
        }
    }
    closeSocket(first);
    closeSocket(second);
    std::lock_guard<std::mutex> lock(stateMutex);
    stats.tcp[lane] = {};
    busy[lane] = false;
}

void usage(const char *program)
{
    std::cerr << "Usage: " << program << " [--listen IPv4] [--port PORT] [--token 64_HEX]\n"
              << "  BIBILABO_RELAY_TOKEN may provide --token (recommended).\n"
              << "  The relay forwards opaque TLS bytes; the PSK is never supplied here.\n";
}

bool parsePort(std::string_view text, std::uint16_t &port)
{
    unsigned int parsed = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size()
        || parsed == 0 || parsed > 65535)
        return false;
    port = static_cast<std::uint16_t>(parsed);
    return true;
}

} // namespace

int main(int argc, char **argv)
{
    std::string listenAddress = "0.0.0.0";
    std::uint16_t port = 7474;
    const char *environmentToken = std::getenv("BIBILABO_RELAY_TOKEN");
    std::string token = environmentToken ? environmentToken : "";

    for (int index = 1; index < argc; ++index) {
        const std::string_view argument(argv[index]);
        if (argument == "--help" || argument == "-h") {
            usage(argv[0]);
            return 0;
        }
        if (index + 1 >= argc) {
            usage(argv[0]);
            return 2;
        }
        const std::string_view value(argv[++index]);
        if (argument == "--listen")
            listenAddress = value;
        else if (argument == "--token")
            token = value;
        else if (argument == "--port") {
            if (!parsePort(value, port)) {
                std::cerr << "Invalid TCP port\n";
                return 2;
            }
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    if (!validHex(token)) {
        std::cerr << "Set BIBILABO_RELAY_TOKEN to a random 64-character hex string.\n";
        return 2;
    }
    token = lowercase(token);

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (::inet_pton(AF_INET, listenAddress.c_str(), &address.sin_addr) != 1) {
        std::cerr << "--listen must be an IPv4 address\n";
        return 2;
    }
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) {
        std::cerr << "Could not create relay socket\n";
        return 1;
    }
    int reuse = 1;
    ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    if (::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) < 0
        || ::listen(listener, 16) < 0 || !makeNonblocking(listener)) {
        std::cerr << "Could not bind/listen on " << listenAddress << ':' << port << '\n';
        ::close(listener);
        return 1;
    }

    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    std::cout << "Relay listening on " << listenAddress << ':' << port << '\n';

    struct Pending {
        int fd = -1;
        bool version2 = false;
        std::chrono::steady_clock::time_point since{};
    };
    std::array<std::array<Pending, 2>, 2> pending{};
    std::array<bool, 2> busy{false, false};
    std::array<std::thread, 2> workers;
    RelayStats stats;
    std::mutex stateMutex;

    while (!g_stopping) {
        pollfd pfd{listener, POLLIN, 0};
        const int result = ::poll(&pfd, 1, 500);
        if (result < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        for (int lane = 0; lane < 2; ++lane) {
            for (int side = 0; side < 2; ++side) {
                Pending &entry = pending[lane][side];
                if (entry.fd >= 0
                    && ((!entry.version2
                         && now - entry.since > std::chrono::milliseconds(kPendingTimeoutMs))
                        || pendingDisconnected(entry.fd)))
                    closeSocket(entry.fd);
            }
        }
        if (result == 0 || !(pfd.revents & POLLIN))
            continue;

        while (!g_stopping) {
            sockaddr_in peer{};
            socklen_t peerLength = sizeof(peer);
            int accepted = ::accept(listener, reinterpret_cast<sockaddr *>(&peer),
                                    &peerLength);
            if (accepted < 0) {
                if (errno == EINTR)
                    continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    break;
                break;
            }
            if (!makeNonblocking(accepted)) {
                ::close(accepted);
                continue;
            }
            enableKeepalive(accepted);
            std::array<unsigned char, kPrefaceSize> preface{};
            int lane = 0;
            int side = 0;
            bool version2 = false;
            const bool gotPreface = readPreface(accepted, preface);
            if (gotPreface && std::memcmp(preface.data(), kStatsMagic, 4) == 0) {
                int statsSide = 0;
                if (validateStatsRequest(preface, token, statsSide))
                    sendStatsReply(accepted, stats, stateMutex);
                closeSocket(accepted);
                continue;
            }
            const AdmissionResult admission = gotPreface
                ? validateAdmission(preface, token, lane, side, version2)
                : AdmissionResult::Malformed;
            if (admission != AdmissionResult::Accepted) {
                if (version2 && admission == AdmissionResult::Denied)
                    sendReply(accepted, 'D');
                closeSocket(accepted);
                continue;
            }

            int first = -1;
            int second = -1;
            bool firstV2 = false;
            bool secondV2 = false;
            bool pairReady = false;
            bool unavailable = false;
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                Pending &slot = pending[lane][side];
                if (busy[lane] || slot.fd >= 0) {
                    unavailable = true;
                } else {
                    slot.fd = accepted;
                    slot.version2 = version2;
                    slot.since = std::chrono::steady_clock::now();
                    if (pending[lane][0].fd >= 0 && pending[lane][1].fd >= 0) {
                        first = pending[lane][0].fd;
                        second = pending[lane][1].fd;
                        firstV2 = pending[lane][0].version2;
                        secondV2 = pending[lane][1].version2;
                        pending[lane][0].fd = -1;
                        pending[lane][1].fd = -1;
                        busy[lane] = true;
                        pairReady = true;
                    }
                }
            }
            if (unavailable) {
                if (version2)
                    sendReply(accepted, 'B');
                closeSocket(accepted);
                continue;
            }
            if (version2 && !sendReply(accepted, 'W')) {
                if (pairReady) {
                    closeSocket(first);
                    closeSocket(second);
                    std::lock_guard<std::mutex> lock(stateMutex);
                    busy[lane] = false;
                } else {
                    Pending &slot = pending[lane][side];
                    if (slot.fd == accepted)
                        closeSocket(slot.fd);
                }
                continue;
            }
            if (pairReady) {
                if (workers[lane].joinable())
                    workers[lane].join();
                workers[lane] = std::thread(forwardPair, first, second, lane, firstV2, secondV2,
                                             std::ref(busy), std::ref(stateMutex), std::ref(stats));
            }
        }
    }

    ::close(listener);
    for (auto &lane : pending) {
        for (Pending &entry : lane)
            closeSocket(entry.fd);
    }
    for (std::thread &worker : workers) {
        if (worker.joinable())
            worker.join();
    }
    std::cout << "Relay stopped\n";
    return 0;
}
