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

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

constexpr std::size_t kPrefaceSize = 71;
constexpr char kMagic[] = "BBL1";
constexpr std::size_t kBufferSize = 64U * 1024U;
constexpr int kAdmissionTimeoutMs = 3000;
constexpr int kPendingTimeoutMs = 30000;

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
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
            return false;
        if (!(pfd.revents & POLLIN))
            continue;
        const ssize_t count = ::recv(fd, preface.data() + received, preface.size() - received, 0);
        if (count > 0) {
            received += static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR)
            continue;
        return false;
    }
    return received == preface.size();
}

bool validateAdmission(const std::array<unsigned char, kPrefaceSize> &preface,
                       const std::string &expectedToken, int &lane, int &side)
{
    if (std::memcmp(preface.data(), kMagic, 4) != 0
        || preface[4] != 1 || preface[5] > 1 || preface[6] > 1)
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
    lane = preface[5];
    side = preface[6];
    return true;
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

bool makeNonblocking(int fd)
{
    const int flags = ::fcntl(fd, F_GETFL, 0);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

void forwardPair(int first, int second, int lane, std::array<bool, 2> &busy,
                 std::mutex &stateMutex)
{
    if (!makeNonblocking(first) || !makeNonblocking(second)) {
        closeSocket(first);
        closeSocket(second);
        std::lock_guard<std::mutex> lock(stateMutex);
        busy[lane] = false;
        return;
    }

    ByteQueue firstToSecond;
    ByteQueue secondToFirst;
    bool open = true;
    while (open && !g_stopping) {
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
            if (count > 0)
                secondToFirst.consumed(static_cast<std::size_t>(count));
            else if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                open = false;
        }
        if (descriptors[1].revents & POLLOUT) {
            const ssize_t count = ::send(second, firstToSecond.writePointer(),
                                         firstToSecond.writeSpan(), MSG_NOSIGNAL);
            if (count > 0)
                firstToSecond.consumed(static_cast<std::size_t>(count));
            else if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                open = false;
        }
    }
    closeSocket(first);
    closeSocket(second);
    std::lock_guard<std::mutex> lock(stateMutex);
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
        std::chrono::steady_clock::time_point since{};
    };
    std::array<std::array<Pending, 2>, 2> pending{};
    std::array<bool, 2> busy{false, false};
    std::array<std::thread, 2> workers;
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
                    && now - entry.since > std::chrono::milliseconds(kPendingTimeoutMs))
                    closeSocket(entry.fd);
            }
        }
        if (result == 0 || !(pfd.revents & POLLIN))
            continue;

        while (!g_stopping) {
            sockaddr_in peer{};
            socklen_t peerLength = sizeof(peer);
            const int accepted = ::accept(listener, reinterpret_cast<sockaddr *>(&peer),
                                          &peerLength);
            if (accepted < 0) {
                if (errno == EINTR)
                    continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    break;
                break;
            }
            timeval timeout{3, 0};
            ::setsockopt(accepted, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            std::array<unsigned char, kPrefaceSize> preface{};
            int lane = 0;
            int side = 0;
            const bool admitted = readPreface(accepted, preface)
                && validateAdmission(preface, token, lane, side);
            timeval noTimeout{};
            ::setsockopt(accepted, SOL_SOCKET, SO_RCVTIMEO, &noTimeout, sizeof(noTimeout));
            if (!admitted) {
                ::shutdown(accepted, SHUT_RDWR);
                ::close(accepted);
                continue;
            }

            int first = -1;
            int second = -1;
            bool pairReady = false;
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                Pending &slot = pending[lane][side];
                if (busy[lane] || slot.fd >= 0) {
                    ::shutdown(accepted, SHUT_RDWR);
                    ::close(accepted);
                    continue;
                }
                slot.fd = accepted;
                slot.since = std::chrono::steady_clock::now();
                if (pending[lane][0].fd >= 0 && pending[lane][1].fd >= 0) {
                    first = pending[lane][0].fd;
                    second = pending[lane][1].fd;
                    pending[lane][0].fd = -1;
                    pending[lane][1].fd = -1;
                    busy[lane] = true;
                    pairReady = true;
                }
            }
            if (pairReady) {
                if (workers[lane].joinable())
                    workers[lane].join();
                workers[lane] = std::thread(forwardPair, first, second, lane,
                                             std::ref(busy), std::ref(stateMutex));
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
