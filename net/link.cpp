#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include "../api.h"

#include <QMetaObject>
#include <QTimer>
#include <QTcpSocket>
#include <QString>
#include <QVariantMap>

#include <openssl/crypto.h>
#include <openssl/ssl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>

#ifndef _WIN32
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef __linux__
#include <netinet/tcp.h>
#endif
#endif

namespace {

#ifdef _WIN32
using Socket = SOCKET;
using PollFd = WSAPOLLFD;
constexpr Socket kInvalidSocket = INVALID_SOCKET;
constexpr short kPollRead = POLLRDNORM;
constexpr short kPollWrite = POLLWRNORM;
#else
using Socket = int;
using PollFd = pollfd;
constexpr Socket kInvalidSocket = -1;
constexpr short kPollRead = POLLIN;
constexpr short kPollWrite = POLLOUT;
#endif

constexpr std::size_t kPrefaceSize = 71;
constexpr std::size_t kAudioMaxFrame = 1U * 1024U * 1024U;
constexpr std::size_t kVideoMaxFrame = 8U * 1024U * 1024U;
constexpr std::size_t kAudioQueueLimit = 2U * 1024U * 1024U;
constexpr std::size_t kVideoQueueLimit = 24U * 1024U * 1024U;
constexpr std::size_t kAudioReceiveLimit = 4U * 1024U * 1024U;
constexpr std::size_t kVideoReceiveLimit = 24U * 1024U * 1024U;
constexpr std::size_t kAudioQueueFrameLimit = 1024;
constexpr std::size_t kVideoQueueFrameLimit = 512;
constexpr char kAdmissionMagic[] = "BBL2";
constexpr char kStatsMagic[] = "BBS1";
constexpr int kStatsReplySize = 109;

int lastSocketError()
{
#ifdef _WIN32
    return ::WSAGetLastError();
#else
    return errno;
#endif
}

bool isInterrupted(int error)
{
#ifdef _WIN32
    return error == WSAEINTR;
#else
    return error == EINTR;
#endif
}

bool wouldBlock(int error)
{
#ifdef _WIN32
    return error == WSAEWOULDBLOCK;
#else
    return error == EAGAIN || error == EWOULDBLOCK;
#endif
}

void closeSocket(Socket socket)
{
#ifdef _WIN32
    ::closesocket(socket);
#else
    ::close(socket);
#endif
}

bool setNonBlocking(Socket socket)
{
#ifdef _WIN32
    u_long enabled = 1;
    return ::ioctlsocket(socket, FIONBIO, &enabled) == 0;
#else
    const int oldFlags = ::fcntl(socket, F_GETFL, 0);
    return oldFlags >= 0 && ::fcntl(socket, F_SETFL, oldFlags | O_NONBLOCK) == 0;
#endif
}

int pollSockets(PollFd *fds, unsigned long count, int timeoutMs)
{
#ifdef _WIN32
    return ::WSAPoll(fds, count, timeoutMs);
#else
    return ::poll(fds, count, timeoutMs);
#endif
}

int socketConnect(Socket socket, const sockaddr *address, std::size_t addressLength)
{
#ifdef _WIN32
    return ::connect(socket, address, static_cast<int>(addressLength));
#else
    return ::connect(socket, address, static_cast<socklen_t>(addressLength));
#endif
}

int initializeSockets()
{
#ifdef _WIN32
    struct Runtime {
        int error = 0;
        Runtime()
        {
            WSADATA data{};
            error = ::WSAStartup(MAKEWORD(2, 2), &data);
        }
        ~Runtime()
        {
            if (error == 0)
                ::WSACleanup();
        }
    };
    static const Runtime runtime;
    return runtime.error;
#else
    return 0;
#endif
}

bool validHex(const QByteArray &text)
{
    if (text.size() != 64)
        return false;
    for (const char c : text) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')
              || (c >= 'A' && c <= 'F')))
            return false;
    }
    return true;
}

QByteArray lowerHex(QByteArray value)
{
    for (char &c : value) {
        if (c >= 'A' && c <= 'F')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return value;
}

int laneForTrack(Track track)
{
    return track == Track::Video ? 1 : 0;
}

std::size_t maxFrameForTrack(Track track)
{
    return laneForTrack(track) == 1 ? kVideoMaxFrame : kAudioMaxFrame;
}

struct TcpSnapshot {
    bool available = false;
    std::uint32_t rttMs = 0;
    std::uint32_t retransmissions = 0;
};

TcpSnapshot tcpSnapshot(Socket socket)
{
    TcpSnapshot snapshot;
#if defined(__linux__)
    tcp_info info{};
    socklen_t size = sizeof(info);
    if (::getsockopt(socket, IPPROTO_TCP, TCP_INFO, &info, &size) == 0) {
        snapshot.available = true;
        snapshot.rttMs = (info.tcpi_rtt + 500U) / 1000U;
        snapshot.retransmissions = info.tcpi_total_retrans;
    }
#else
    (void)socket;
#endif
    return snapshot;
}

bool validTrackByte(quint8 value)
{
    return value <= static_cast<quint8>(Track::System);
}

int waitForFd(Socket socket, short events, int timeoutMs, const std::atomic_bool &stopping)
{
    PollFd pfd{};
    pfd.fd = socket;
    pfd.events = events;
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(timeoutMs);
    while (!stopping.load(std::memory_order_relaxed)) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
            return 0;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - now).count();
        const int result = pollSockets(&pfd, 1,
                                       static_cast<int>(std::max<std::int64_t>(1, remaining)));
        if (result > 0)
            return pfd.revents;
        if (result == 0)
            return 0;
        if (!isInterrupted(lastSocketError()))
            return -1;
    }
    return -1;
}

Socket connectToRelay(const QString &host, quint16 port, const std::atomic_bool &stopping)
{
    const QByteArray hostUtf8 = host.toUtf8();
    const QByteArray portUtf8 = QByteArray::number(port);
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    addrinfo *addresses = nullptr;
    if (::getaddrinfo(hostUtf8.constData(), portUtf8.constData(), &hints, &addresses) != 0)
        return kInvalidSocket;

    Socket connected = kInvalidSocket;
    for (addrinfo *address = addresses; address && !stopping.load(); address = address->ai_next) {
        const Socket socket = ::socket(address->ai_family, address->ai_socktype,
                                       address->ai_protocol);
        if (socket == kInvalidSocket)
            continue;
        if (!setNonBlocking(socket)) {
            closeSocket(socket);
            continue;
        }
        int result = socketConnect(socket, address->ai_addr, address->ai_addrlen);
#ifdef _WIN32
        const int connectError = result == SOCKET_ERROR ? lastSocketError() : 0;
        const bool connectInProgress = connectError == WSAEWOULDBLOCK
            || connectError == WSAEINPROGRESS;
#else
        const bool connectInProgress = result < 0 && errno == EINPROGRESS;
#endif
        if (connectInProgress) {
            const int events = waitForFd(socket, kPollWrite, 3000, stopping);
            int socketError = 0;
#ifdef _WIN32
            int errorSize = sizeof(socketError);
            const int optionResult = ::getsockopt(socket, SOL_SOCKET, SO_ERROR,
                                                  reinterpret_cast<char *>(&socketError),
                                                  &errorSize);
#else
            socklen_t errorSize = sizeof(socketError);
            const int optionResult = ::getsockopt(socket, SOL_SOCKET, SO_ERROR,
                                                  &socketError, &errorSize);
#endif
            if (events <= 0 || optionResult < 0 || socketError != 0) {
                closeSocket(socket);
                continue;
            }
            result = 0;
        }
        if (result == 0) {
            connected = socket;
            break;
        }
        closeSocket(socket);
    }
    ::freeaddrinfo(addresses);
    return connected;
}

bool sendAll(Socket socket, const char *data, std::size_t length,
             const std::atomic_bool &stopping)
{
    std::size_t offset = 0;
    while (offset < length && !stopping.load(std::memory_order_relaxed)) {
        const int chunkSize = static_cast<int>(std::min<std::size_t>(
            length - offset, static_cast<std::size_t>(INT_MAX)));
#ifdef _WIN32
        const int sent = ::send(socket, data + offset, chunkSize, 0);
#else
        const ssize_t sent = ::send(socket, data + offset, static_cast<std::size_t>(chunkSize),
                                    MSG_NOSIGNAL);
#endif
        if (sent > 0) {
            offset += static_cast<std::size_t>(sent);
            continue;
        }
        const int error = lastSocketError();
        if (sent < 0 && isInterrupted(error))
            continue;
        if (sent < 0 && wouldBlock(error)) {
            if (waitForFd(socket, kPollWrite, 2000, stopping) > 0)
                continue;
        }
        return false;
    }
    return offset == length;
}

enum class StatusReadResult { Byte, Timeout, Disconnected, Error, Stopped };

StatusReadResult readStatusByte(Socket socket, char &value, int timeoutMs,
                                const std::atomic_bool &stopping)
{
    const auto deadline = timeoutMs >= 0
        ? std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs)
        : std::chrono::steady_clock::time_point::max();
    PollFd pfd{};
    pfd.fd = socket;
    pfd.events = kPollRead;
    while (!stopping.load(std::memory_order_relaxed)) {
        int pollTimeout = 500;
        if (timeoutMs >= 0) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                return StatusReadResult::Timeout;
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - now).count();
            pollTimeout = static_cast<int>(std::min<std::int64_t>(pollTimeout,
                                                                  std::max<std::int64_t>(1, remaining)));
        }
        const int result = pollSockets(&pfd, 1, pollTimeout);
        if (result < 0) {
            if (isInterrupted(lastSocketError()))
                continue;
            return StatusReadResult::Error;
        }
        if (result == 0)
            continue;

        if (pfd.revents & kPollRead) {
            const int received = ::recv(socket, &value, 1, 0);
            if (received == 1)
                return StatusReadResult::Byte;
            if (received == 0)
                return StatusReadResult::Disconnected;
            const int error = lastSocketError();
            if (isInterrupted(error) || wouldBlock(error))
                continue;
            return StatusReadResult::Error;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
            return StatusReadResult::Disconnected;
    }
    return StatusReadResult::Stopped;
}

unsigned int pskClientCallback(SSL *ssl, const char *, char *identity,
                               unsigned int maxIdentityLength, unsigned char *psk,
                               unsigned int maxPskLength)
{
    constexpr char kIdentity[] = "bibilabo";
    auto *key = static_cast<const std::array<unsigned char, 32> *>(SSL_get_app_data(ssl));
    if (!key || maxIdentityLength < sizeof(kIdentity) || maxPskLength < key->size())
        return 0;
    std::memcpy(identity, kIdentity, sizeof(kIdentity));
    std::memcpy(psk, key->data(), key->size());
    return static_cast<unsigned int>(key->size());
}

unsigned int pskServerCallback(SSL *ssl, const char *identity, unsigned char *psk,
                               unsigned int maxPskLength)
{
    auto *key = static_cast<const std::array<unsigned char, 32> *>(SSL_get_app_data(ssl));
    if (!key || !identity || std::strcmp(identity, "bibilabo") != 0
        || maxPskLength < key->size())
        return 0;
    std::memcpy(psk, key->data(), key->size());
    return static_cast<unsigned int>(key->size());
}

SSL_CTX *makeClientContext()
{
    SSL_CTX *context = SSL_CTX_new(TLS_method());
    if (!context)
        return nullptr;
    if (SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION) != 1
        || SSL_CTX_set_max_proto_version(context, TLS1_2_VERSION) != 1
        || SSL_CTX_set_cipher_list(context, "PSK-AES128-GCM-SHA256") != 1) {
        SSL_CTX_free(context);
        return nullptr;
    }
    SSL_CTX_set_psk_client_callback(context, pskClientCallback);
    SSL_CTX_set_psk_server_callback(context, pskServerCallback);
    SSL_CTX_set_options(context, SSL_OP_NO_TICKET);
    return context;
}

bool finishTlsHandshake(SSL *ssl, Socket socket, bool asServer,
                        const std::atomic_bool &stopping)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (!stopping.load(std::memory_order_relaxed)
           && std::chrono::steady_clock::now() < deadline) {
        const int result = asServer ? SSL_accept(ssl) : SSL_connect(ssl);
        if (result == 1)
            return true;
        const int error = SSL_get_error(ssl, result);
        short events = 0;
        if (error == SSL_ERROR_WANT_READ)
            events = kPollRead;
        else if (error == SSL_ERROR_WANT_WRITE)
            events = kPollWrite;
        else {
            return false;
        }
        const int ready = waitForFd(socket, events, 500, stopping);
        if (ready < 0 || (ready & (POLLERR | POLLHUP | POLLNVAL)))
            return false;
    }
    return false;
}

QByteArray makeAdmissionPreface(const QByteArray &token, int lane, bool sideB)
{
    QByteArray preface;
    preface.reserve(static_cast<int>(kPrefaceSize));
    preface.append(kAdmissionMagic, 4);
    preface.append(char(1)); // protocol version
    preface.append(static_cast<char>(lane));
    preface.append(sideB ? char(1) : char(0));
    preface.append(token);
    return preface;
}

const char *stateName(Link::State state)
{
    switch (state) {
    case Link::State::Connecting:
        return "Connecting";
    case Link::State::RelayUnavailable:
        return "RelayUnavailable";
    case Link::State::AwaitingAdmission:
        return "AwaitingAdmission";
    case Link::State::WaitingPeer:
        return "WaitingPeer";
    case Link::State::TlsHandshake:
        return "TlsHandshake";
    case Link::State::Connected:
        return "Connected";
    case Link::State::Denied:
        return "Denied";
    case Link::State::Busy:
        return "Busy";
    case Link::State::NoAcknowledgement:
        return "NoAcknowledgement";
    case Link::State::Unsupported:
        return "Unsupported";
    case Link::State::RelayDisconnected:
        return "RelayDisconnected";
    case Link::State::TlsFailed:
        return "TlsFailed";
    }
    return "Unknown";
}

} // namespace

struct Link::Impl {
    struct TrackCounters {
        quint64 txBytes = 0;
        quint64 rxBytes = 0;
        quint64 txFrames = 0;
        quint64 rxFrames = 0;
    };

    struct Delivery {
        Track track;
        QByteArray payload;
    };

    struct Lane {
        std::thread worker;
        std::deque<QByteArray> transmit;
        std::size_t transmitBytes = 0;
        std::size_t transmitFrames = 0;
        std::deque<Delivery> receive;
        std::size_t receiveBytes = 0;
        std::array<TrackCounters, 4> tracks{};
        quint64 txBytes = 0;
        quint64 rxBytes = 0;
        quint64 txDrops = 0;
        quint64 rxDrops = 0;
        quint64 tcpRetransmissions = 0;
        quint32 tcpRttMs = 0;
        bool tcpAvailable = false;
        bool deliveryScheduled = false;
        bool connected = false;
        bool stateReported = false;
        Link::State state = Link::State::Connecting;
    };

    explicit Impl(Link *owner)
        : q(owner), probeTimer(new QTimer(owner)), probeTimeout(new QTimer(owner)),
          probeSocket(new QTcpSocket(owner))
    {
        probeTimer->setInterval(3000);
        probeTimeout->setSingleShot(true);
        QObject::connect(probeTimer, &QTimer::timeout, q, [this] { startRelayProbe(); });
        QObject::connect(probeTimeout, &QTimer::timeout, q, [this] {
            clearRelaySnapshot();
            probeResponse.clear();
            probeSocket->abort();
        });
        QObject::connect(probeSocket, &QTcpSocket::connected, q, [this] {
            QByteArray preface;
            preface.reserve(static_cast<int>(kPrefaceSize));
            preface.append(kStatsMagic, 4);
            preface.append(char(1));
            preface.append(char(0));
            preface.append(sideB ? char(1) : char(0));
            preface.append(relayToken);
            probeResponse.clear();
            probeSocket->write(preface);
        });
        QObject::connect(probeSocket, &QTcpSocket::readyRead, q, [this] {
            probeResponse.append(probeSocket->readAll());
            if (probeResponse.size() > kStatsReplySize) {
                clearRelaySnapshot();
                probeTimeout->stop();
                probeSocket->abort();
                return;
            }
            if (probeResponse.size() == kStatsReplySize) {
                storeRelayReply(probeResponse);
                probeTimeout->stop();
                probeSocket->disconnectFromHost();
            }
        });
        QObject::connect(probeSocket, &QTcpSocket::errorOccurred, q,
                         [this](QAbstractSocket::SocketError) {
            if (probeResponse.size() != kStatsReplySize)
                clearRelaySnapshot();
            probeTimeout->stop();
        });
    }

    Link *q;
    std::mutex mutex;
    std::condition_variable deliverySpace;
    std::array<Lane, 2> lanes;
    std::atomic_bool stopping{true};
    bool reportedOnline = false;
    QTimer *probeTimer;
    QTimer *probeTimeout;
    QTcpSocket *probeSocket;
    QString relayHost;
    quint16 relayPort = 0;
    QByteArray relayToken;
    bool sideB = false;
    bool probeActive = false;
    QByteArray probeResponse;
    QVariantMap relaySnapshot;
    std::array<quint64, 4> relayForwardTotals{};
    std::array<quint32, 4> relayRetransmissionTotals{};
    std::array<bool, 4> relayRetransmissionAvailable{};
    quint64 relayCpuTotalMs = 0;
    std::chrono::steady_clock::time_point relayLastReply{};
    bool relayHaveTotals = false;
    bool relayUnread = false;

    static std::size_t deliveryCharge(const Delivery &delivery)
    {
        return static_cast<std::size_t>(delivery.payload.size()) + 5U;
    }

    static void discardOldestVideoFrame(Lane &lane)
    {
        auto oldestFrame = std::find_if(lane.transmit.begin(), lane.transmit.end(),
                                        [](const QByteArray &frame) { return frame.size() > 5; });
        if (oldestFrame == lane.transmit.end())
            oldestFrame = lane.transmit.begin();
        if (oldestFrame != lane.transmit.end()) {
            lane.transmitBytes -= static_cast<std::size_t>(oldestFrame->size());
            if (lane.transmitFrames > 0)
                --lane.transmitFrames;
            ++lane.txDrops;
            lane.transmit.erase(oldestFrame);
        }
    }

    static void discardOldestVideoDelivery(Lane &lane)
    {
        auto oldestFrame = std::find_if(lane.receive.begin(), lane.receive.end(),
                                        [](const Delivery &delivery) {
            return !delivery.payload.isEmpty();
        });
        if (oldestFrame == lane.receive.end())
            oldestFrame = lane.receive.begin();
        if (oldestFrame != lane.receive.end()) {
            lane.receiveBytes -= deliveryCharge(*oldestFrame);
            ++lane.rxDrops;
            lane.receive.erase(oldestFrame);
        }
    }

    void setRelayProbeActive(bool active)
    {
        probeActive = active;
        if (!active) {
            probeTimer->stop();
            probeTimeout->stop();
            probeSocket->abort();
            probeResponse.clear();
            relaySnapshot.clear();
            relayUnread = false;
            return;
        }
        if (!relayHost.isEmpty() && relayPort != 0) {
            probeTimer->start();
            startRelayProbe();
        }
    }

    void startRelayProbe()
    {
        if (!probeActive || relayHost.isEmpty() || relayPort == 0
            || probeSocket->state() != QAbstractSocket::UnconnectedState)
            return;
        probeResponse.clear();
        probeTimeout->start(1800);
        probeSocket->connectToHost(relayHost, relayPort);
    }

    static quint32 readU32(const char *bytes)
    {
        const auto *value = reinterpret_cast<const unsigned char *>(bytes);
        return (static_cast<quint32>(value[0]) << 24U)
            | (static_cast<quint32>(value[1]) << 16U)
            | (static_cast<quint32>(value[2]) << 8U)
            | static_cast<quint32>(value[3]);
    }

    static quint64 readU64(const char *bytes)
    {
        const auto *value = reinterpret_cast<const unsigned char *>(bytes);
        quint64 result = 0;
        for (int index = 0; index < 8; ++index)
            result = (result << 8U) | value[index];
        return result;
    }

    static bool parseRelayReply(const QByteArray &reply, QVariantMap &gauges,
                                std::array<quint64, 4> &forwardTotals,
                                std::array<quint32, 4> &retransmissionTotals,
                                std::array<bool, 4> &retransmissionAvailable,
                                quint64 &cpuTotalMs)
    {
        if (reply.size() != kStatsReplySize || reply.left(4) != QByteArray(kStatsMagic, 4)
            || static_cast<unsigned char>(reply[4]) != 1)
            return false;

        int offset = 5;
        int laneIndex = 0;
        for (const QString &lane : {QStringLiteral("audio"), QStringLiteral("video")}) {
            int endpointIndex = 0;
            for (const QString &endpoint : {QStringLiteral("a"), QStringLiteral("b")}) {
                const quint32 rtt = readU32(reply.constData() + offset);
                offset += 4;
                const quint32 retrans = readU32(reply.constData() + offset);
                offset += 4;
                const quint32 queued = readU32(reply.constData() + offset);
                offset += 4;
                const quint32 forwardQueued = readU32(reply.constData() + offset);
                offset += 4;
                if (rtt != std::numeric_limits<quint32>::max())
                    gauges.insert(lane + QLatin1Char('_') + endpoint
                                      + QStringLiteral("_rtt_ms"), rtt);
                if (retrans != std::numeric_limits<quint32>::max()) {
                    retransmissionTotals[laneIndex * 2 + endpointIndex] = retrans;
                    retransmissionAvailable[laneIndex * 2 + endpointIndex] = true;
                }
                if (queued != std::numeric_limits<quint32>::max())
                    gauges.insert(lane + QLatin1Char('_') + endpoint
                                      + QStringLiteral("_send_queue_bytes"), queued);
                gauges.insert(lane + QLatin1Char('_') + endpoint
                                  + QStringLiteral("_forward_queue_bytes"), forwardQueued);
                ++endpointIndex;
            }
            forwardTotals[laneIndex * 2] = readU64(reply.constData() + offset);
            offset += 8;
            forwardTotals[laneIndex * 2 + 1] = readU64(reply.constData() + offset);
            offset += 8;
            ++laneIndex;
        }
        cpuTotalMs = readU64(reply.constData() + offset);
        offset += 8;
        return offset == reply.size();
    }

    void clearRelaySnapshot()
    {
        relaySnapshot.clear();
        relayUnread = false;
    }

    void storeRelayReply(const QByteArray &reply)
    {
        QVariantMap gauges;
        std::array<quint64, 4> forwardTotals{};
        std::array<quint32, 4> retransmissionTotals{};
        std::array<bool, 4> retransmissionAvailable{};
        quint64 cpuTotalMs = 0;
        if (!parseRelayReply(reply, gauges, forwardTotals, retransmissionTotals,
                             retransmissionAvailable, cpuTotalMs)) {
            clearRelaySnapshot();
            return;
        }

        const auto now = std::chrono::steady_clock::now();
        quint64 intervalMs = 0;
        if (relayHaveTotals) {
            intervalMs = static_cast<quint64>(
                std::chrono::duration_cast<std::chrono::milliseconds>(now - relayLastReply).count());
        }
        const std::array<QString, 2> laneNames{
            QStringLiteral("audio"), QStringLiteral("video")};
        for (int lane = 0; lane < 2; ++lane) {
            const QString &name = laneNames[static_cast<std::size_t>(lane)];
            const quint64 abTotal = forwardTotals[static_cast<std::size_t>(lane * 2)];
            const quint64 baTotal = forwardTotals[static_cast<std::size_t>(lane * 2 + 1)];
            const quint64 abDelta = relayHaveTotals && abTotal >= relayForwardTotals[lane * 2]
                ? abTotal - relayForwardTotals[lane * 2] : (relayHaveTotals ? abTotal : 0);
            const quint64 baDelta = relayHaveTotals && baTotal >= relayForwardTotals[lane * 2 + 1]
                ? baTotal - relayForwardTotals[lane * 2 + 1]
                : (relayHaveTotals ? baTotal : 0);
            gauges.insert(name + QStringLiteral("_forward_ab_bytes"), QVariant::fromValue(abDelta));
            gauges.insert(name + QStringLiteral("_forward_ba_bytes"), QVariant::fromValue(baDelta));
            for (int endpoint = 0; endpoint < 2; ++endpoint) {
                const int index = lane * 2 + endpoint;
                if (!retransmissionAvailable[static_cast<std::size_t>(index)])
                    continue;
                const quint32 total = retransmissionTotals[static_cast<std::size_t>(index)];
                const quint32 delta = relayHaveTotals
                        && relayRetransmissionAvailable[static_cast<std::size_t>(index)]
                        && total >= relayRetransmissionTotals[index]
                    ? total - relayRetransmissionTotals[index]
                    : (relayHaveTotals && relayRetransmissionAvailable[static_cast<std::size_t>(index)]
                           ? total : 0);
                const QString endpointName = name + QLatin1Char('_')
                    + (endpoint == 0 ? QStringLiteral("a") : QStringLiteral("b"));
                gauges.insert(endpointName + QStringLiteral("_retrans"), delta);
            }
        }
        if (relayHaveTotals && intervalMs > 0 && cpuTotalMs >= relayCpuTotalMs) {
            const double cpuPercent =
                static_cast<double>(cpuTotalMs - relayCpuTotalMs) * 100.0
                / static_cast<double>(intervalMs);
            gauges.insert(QStringLiteral("relay_cpu_percent"), cpuPercent);
        }
        gauges.insert(QStringLiteral("relay_sample_new"), true);
        gauges.insert(QStringLiteral("relay_sample_interval_ms"),
                      QVariant::fromValue(intervalMs));
        gauges.insert(QStringLiteral("relay_sample_age_ms"), 0);
        relaySnapshot = std::move(gauges);
        relayForwardTotals = forwardTotals;
        relayRetransmissionTotals = retransmissionTotals;
        relayRetransmissionAvailable = retransmissionAvailable;
        relayCpuTotalMs = cpuTotalMs;
        relayLastReply = now;
        relayHaveTotals = true;
        relayUnread = true;
    }

    void sampleTcpInfo(int laneIndex, Socket socket, quint32 &previousRetrans,
                       bool &havePreviousRetrans)
    {
        const TcpSnapshot info = tcpSnapshot(socket);
        std::lock_guard<std::mutex> lock(mutex);
        Lane &lane = lanes[laneIndex];
        lane.tcpAvailable = info.available;
        if (!info.available) {
            havePreviousRetrans = false;
            return;
        }
        lane.tcpRttMs = info.rttMs;
        if (havePreviousRetrans && info.retransmissions >= previousRetrans)
            lane.tcpRetransmissions += info.retransmissions - previousRetrans;
        previousRetrans = info.retransmissions;
        havePreviousRetrans = true;
    }

    void reportLaneState(int laneIndex, Link::State state)
    {
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            Lane &lane = lanes[laneIndex];
            changed = !lane.stateReported || lane.state != state;
            if (changed) {
                lane.state = state;
                lane.stateReported = true;
            }
        }
        if (!changed)
            return;

        const QString laneName = laneIndex == 1 ? QStringLiteral("视频") : QStringLiteral("音频");
        const QByteArray laneUtf8 = laneName.toUtf8();
        std::fprintf(stderr, "[BibiLabo] %s：state=%s\n",
                     laneUtf8.constData(), stateName(state));
        std::fflush(stderr);

        QMetaObject::invokeMethod(q, [owner = q, laneIndex, state] {
            emit owner->laneState(laneIndex, state);
        }, Qt::QueuedConnection);
    }

    void updateConnection(int laneIndex, bool value)
    {
        bool changed = false;
        bool nowOnline = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            lanes[laneIndex].connected = value;
            nowOnline = lanes[0].connected && lanes[1].connected;
            changed = nowOnline != reportedOnline;
            reportedOnline = nowOnline;
        }
        if (changed) {
            QMetaObject::invokeMethod(q, [owner = q, nowOnline] {
                if (owner->d)
                    owner->d->setRelayProbeActive(nowOnline);
                emit owner->online(nowOnline);
            }, Qt::QueuedConnection);
        }
    }

    void drainDeliveries(int laneIndex)
    {
        constexpr int kMaxPacketsPerTurn = 32;
        for (int count = 0; count < kMaxPacketsPerTurn; ++count) {
            Delivery delivery;
            bool haveDelivery = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                Lane &lane = lanes[laneIndex];
                if (!lane.receive.empty()) {
                    delivery = std::move(lane.receive.front());
                    lane.receive.pop_front();
                    lane.receiveBytes -= deliveryCharge(delivery);
                    haveDelivery = true;
                } else {
                    lane.deliveryScheduled = false;
                }
            }
            deliverySpace.notify_all();
            if (!haveDelivery)
                return;
            emit q->received(delivery.track, delivery.payload);
        }

        bool scheduleAgain = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            Lane &lane = lanes[laneIndex];
            if (lane.receive.empty())
                lane.deliveryScheduled = false;
            else
                scheduleAgain = true;
        }
        if (scheduleAgain) {
            QMetaObject::invokeMethod(q, [this, laneIndex] { drainDeliveries(laneIndex); },
                                      Qt::QueuedConnection);
        }
    }

    bool queueDelivery(int laneIndex, Track track, QByteArray payload)
    {
        const std::size_t charge = static_cast<std::size_t>(payload.size()) + 5U;
        const std::size_t limit = laneIndex == 1 ? kVideoReceiveLimit : kAudioReceiveLimit;
        bool scheduleDrain = false;
        {
            std::unique_lock<std::mutex> lock(mutex);
            Lane &lane = lanes[laneIndex];
            if (laneIndex == 0) {
                deliverySpace.wait(lock, [this, &lane, charge] {
                    return stopping.load(std::memory_order_relaxed)
                        || (lane.receiveBytes + charge <= kAudioReceiveLimit
                            && lane.receive.size() < kAudioQueueFrameLimit);
                });
                if (stopping.load(std::memory_order_relaxed))
                    return false;
            } else {
                while ((lane.receiveBytes + charge > limit
                        || lane.receive.size() >= kVideoQueueFrameLimit)
                       && !lane.receive.empty()) {
                    discardOldestVideoDelivery(lane);
                }
            }
            lane.receiveBytes += charge;
            lane.receive.push_back({track, std::move(payload)});
            if (!lane.deliveryScheduled) {
                lane.deliveryScheduled = true;
                scheduleDrain = true;
            }
        }
        if (scheduleDrain) {
            QMetaObject::invokeMethod(q, [this, laneIndex] { drainDeliveries(laneIndex); },
                                      Qt::QueuedConnection);
        }
        return true;
    }

    bool processInput(int laneIndex, QByteArray &input)
    {
        while (input.size() >= 5) {
            const auto *bytes = reinterpret_cast<const unsigned char *>(input.constData());
            const quint8 trackValue = bytes[0];
            const std::uint32_t length = (static_cast<std::uint32_t>(bytes[1]) << 24U)
                | (static_cast<std::uint32_t>(bytes[2]) << 16U)
                | (static_cast<std::uint32_t>(bytes[3]) << 8U)
                | static_cast<std::uint32_t>(bytes[4]);
            if (!validTrackByte(trackValue))
                return false;
            const Track track = static_cast<Track>(trackValue);
            if (laneForTrack(track) != laneIndex || length > maxFrameForTrack(track))
                return false;
            const std::size_t total = 5U + static_cast<std::size_t>(length);
            if (static_cast<std::size_t>(input.size()) < total)
                return true;
            QByteArray payload(input.constData() + 5, static_cast<int>(length));
            input.remove(0, static_cast<int>(total));
            if (!queueDelivery(laneIndex, track, std::move(payload)))
                return false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                TrackCounters &counters = lanes[laneIndex].tracks[trackValue];
                counters.rxBytes += length;
                if (laneIndex == 0)
                    lanes[laneIndex].rxBytes += length;
                if (length > 0)
                    ++counters.rxFrames;
            }
        }
        return true;
    }

    void runLane(int laneIndex, const QString &workerHost, quint16 workerPort,
                 const QByteArray &workerToken, const std::array<unsigned char, 32> &workerPsk,
                 bool workerSideB, bool &didConnect)
    {
        const Socket socket = connectToRelay(workerHost, workerPort, stopping);
        if (socket == kInvalidSocket) {
            if (!stopping.load(std::memory_order_relaxed))
                reportLaneState(laneIndex, Link::State::RelayUnavailable);
            return;
        }
        reportLaneState(laneIndex, Link::State::AwaitingAdmission);

        const QByteArray preface = makeAdmissionPreface(workerToken, laneIndex, workerSideB);
        if (!sendAll(socket, preface.constData(), static_cast<std::size_t>(preface.size()),
                     stopping)) {
            closeSocket(socket);
            if (!stopping.load(std::memory_order_relaxed))
                reportLaneState(laneIndex, Link::State::RelayDisconnected);
            return;
        }

        char response = '\0';
        const StatusReadResult admission = readStatusByte(socket, response, 5000, stopping);
        if (admission != StatusReadResult::Byte || response != 'W') {
            closeSocket(socket);
            if (!stopping.load(std::memory_order_relaxed)) {
                if (admission == StatusReadResult::Byte && response == 'D') {
                    reportLaneState(laneIndex, Link::State::Denied);
                } else if (admission == StatusReadResult::Byte && response == 'B') {
                    reportLaneState(laneIndex, Link::State::Busy);
                } else if (admission == StatusReadResult::Timeout) {
                    reportLaneState(laneIndex, Link::State::NoAcknowledgement);
                } else if (admission == StatusReadResult::Byte) {
                    reportLaneState(laneIndex, Link::State::Unsupported);
                } else if (admission != StatusReadResult::Stopped) {
                    reportLaneState(laneIndex, Link::State::NoAcknowledgement);
                }
            }
            return;
        }
        reportLaneState(laneIndex, Link::State::WaitingPeer);

        const StatusReadResult pairing = readStatusByte(socket, response, -1, stopping);
        if (pairing != StatusReadResult::Byte || response != 'P') {
            closeSocket(socket);
            if (!stopping.load(std::memory_order_relaxed)) {
                if (pairing == StatusReadResult::Byte) {
                    reportLaneState(laneIndex, Link::State::Unsupported);
                } else {
                    reportLaneState(laneIndex, Link::State::RelayDisconnected);
                }
            }
            return;
        }
        reportLaneState(laneIndex, Link::State::TlsHandshake);

        SSL_CTX *context = makeClientContext();
        if (!context) {
            closeSocket(socket);
            if (!stopping.load(std::memory_order_relaxed))
                reportLaneState(laneIndex, Link::State::TlsFailed);
            return;
        }
        SSL *ssl = SSL_new(context);
        if (!ssl) {
            SSL_CTX_free(context);
            closeSocket(socket);
            if (!stopping.load(std::memory_order_relaxed))
                reportLaneState(laneIndex, Link::State::TlsFailed);
            return;
        }
        void *keyData = const_cast<std::array<unsigned char, 32> *>(&workerPsk);
        SSL_set_app_data(ssl, keyData);
        // OpenSSL's socket BIO interface accepts int even on Windows, where SOCKET
        // is pointer-sized. This is the conversion required by SSL_set_fd/BIO_new_socket.
        if (SSL_set_fd(ssl, static_cast<int>(socket)) != 1 || !setNonBlocking(socket)
            || !finishTlsHandshake(ssl, socket, workerSideB, stopping)) {
            SSL_free(ssl);
            SSL_CTX_free(context);
            closeSocket(socket);
            if (!stopping.load(std::memory_order_relaxed))
                reportLaneState(laneIndex, Link::State::TlsFailed);
            return;
        }

        didConnect = true;
        reportLaneState(laneIndex, Link::State::Connected);
        updateConnection(laneIndex, true);
        bool good = true;
        quint32 previousRetransmissions = 0;
        bool havePreviousRetransmissions = false;
        auto nextTcpSample = std::chrono::steady_clock::now();
        QByteArray input;
        input.reserve(64 * 1024);
        QByteArray currentFrame;
        std::size_t writeOffset = 0;
        std::array<char, 16 * 1024> readBuffer{};
        short readInterest = kPollRead;
        short writeInterest = kPollWrite;

        while (!stopping.load(std::memory_order_relaxed) && good) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= nextTcpSample) {
                sampleTcpInfo(laneIndex, socket, previousRetransmissions,
                              havePreviousRetransmissions);
                nextTcpSample = now + std::chrono::seconds(1);
            }
            bool hasQueued = !currentFrame.isEmpty();
            if (!hasQueued) {
                std::lock_guard<std::mutex> lock(mutex);
                Lane &lane = lanes[laneIndex];
                if (!lane.transmit.empty()) {
                    currentFrame = lane.transmit.front();
                    lane.transmit.pop_front();
                    writeOffset = 0;
                    hasQueued = true;
                }
            }

            PollFd pfd{};
            pfd.fd = socket;
            pfd.events = readInterest;
            if (hasQueued)
                pfd.events |= writeInterest;
            const bool sslReadPending = SSL_pending(ssl) > 0;
            const int pollResult = pollSockets(&pfd, 1, sslReadPending ? 0 : 10);
            if (pollResult < 0 && isInterrupted(lastSocketError()))
                continue;
            if (pollResult < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                good = false;
                break;
            }
            if (pollResult == 0 && !sslReadPending)
                continue;

            if (sslReadPending || (pfd.revents & readInterest)) {
                const int readResult = SSL_read(ssl, readBuffer.data(),
                                                static_cast<int>(readBuffer.size()));
                if (readResult > 0) {
                    readInterest = kPollRead;
                    input.append(readBuffer.data(), readResult);
                    if (!processInput(laneIndex, input)) {
                        good = false;
                        break;
                    }
                } else {
                    const int sslError = SSL_get_error(ssl, readResult);
                    if (sslError == SSL_ERROR_WANT_READ)
                        readInterest = kPollRead;
                    else if (sslError == SSL_ERROR_WANT_WRITE)
                        readInterest = kPollWrite;
                    else {
                        good = false;
                        break;
                    }
                }
            }

            if (!hasQueued) {
                std::lock_guard<std::mutex> lock(mutex);
                hasQueued = !lanes[laneIndex].transmit.empty();
            }
            if (hasQueued && (pfd.revents & writeInterest)) {
                if (currentFrame.isEmpty()) {
                    std::lock_guard<std::mutex> lock(mutex);
                    Lane &lane = lanes[laneIndex];
                    if (!lane.transmit.empty()) {
                        currentFrame = lane.transmit.front();
                        lane.transmit.pop_front();
                        writeOffset = 0;
                    }
                }
                if (!currentFrame.isEmpty()) {
                    const int remaining = currentFrame.size() - static_cast<int>(writeOffset);
                    const int writeResult = SSL_write(ssl, currentFrame.constData() + writeOffset,
                                                      remaining);
                    if (writeResult > 0) {
                        writeInterest = kPollWrite;
                        writeOffset += static_cast<std::size_t>(writeResult);
                        if (writeOffset == static_cast<std::size_t>(currentFrame.size())) {
                            {
                                std::lock_guard<std::mutex> lock(mutex);
                                lanes[laneIndex].transmitBytes -=
                                    static_cast<std::size_t>(currentFrame.size());
                                if (lanes[laneIndex].transmitFrames > 0)
                                    --lanes[laneIndex].transmitFrames;
                                const quint8 trackValue =
                                    static_cast<quint8>(currentFrame.at(0));
                                const quint64 payloadBytes =
                                    static_cast<quint64>(currentFrame.size() - 5);
                                TrackCounters &counters = lanes[laneIndex].tracks[trackValue];
                                counters.txBytes += payloadBytes;
                                if (laneIndex == 0)
                                    lanes[laneIndex].txBytes += payloadBytes;
                                if (payloadBytes > 0)
                                    ++counters.txFrames;
                            }
                            currentFrame.clear();
                            writeOffset = 0;
                        }
                    } else {
                        const int sslError = SSL_get_error(ssl, writeResult);
                        if (sslError == SSL_ERROR_WANT_WRITE)
                            writeInterest = kPollWrite;
                        else if (sslError == SSL_ERROR_WANT_READ)
                            writeInterest = kPollRead;
                        else {
                            good = false;
                            break;
                        }
                    }
                }
            }
        }

        if (!currentFrame.isEmpty()) {
            std::lock_guard<std::mutex> lock(mutex);
            lanes[laneIndex].transmitBytes -= static_cast<std::size_t>(currentFrame.size());
            if (lanes[laneIndex].transmitFrames > 0)
                --lanes[laneIndex].transmitFrames;
            if (laneIndex == 1 && currentFrame.size() > 5)
                ++lanes[laneIndex].txDrops;
        }
        SSL_free(ssl);
        SSL_CTX_free(context);
        closeSocket(socket);
        updateConnection(laneIndex, false);
        if (!stopping.load(std::memory_order_relaxed))
            reportLaneState(laneIndex, Link::State::RelayDisconnected);
        {
            std::lock_guard<std::mutex> lock(mutex);
            lanes[laneIndex].tcpAvailable = false;
        }
    }

    void laneMain(int laneIndex, QString workerHost, quint16 workerPort,
                  QByteArray workerToken, const std::array<unsigned char, 32> &workerPsk,
                  bool workerSideB)
    {
#ifndef _WIN32
        sigset_t blockedSignals;
        ::sigemptyset(&blockedSignals);
        ::sigaddset(&blockedSignals, SIGPIPE);
        ::pthread_sigmask(SIG_BLOCK, &blockedSignals, nullptr);
#endif

        reportLaneState(laneIndex, Link::State::Connecting);
        int retryMs = 250;
        while (!stopping.load(std::memory_order_relaxed)) {
            bool didConnect = false;
            runLane(laneIndex, workerHost, workerPort, workerToken, workerPsk,
                    workerSideB, didConnect);
            if (stopping.load(std::memory_order_relaxed))
                break;
            if (didConnect) {
                retryMs = 250;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(retryMs));
            retryMs = std::min(retryMs * 2, 5000);
        }
    }

    void stop()
    {
        stopping.store(true, std::memory_order_relaxed);
        deliverySpace.notify_all();
        for (Lane &lane : lanes) {
            if (lane.worker.joinable())
                lane.worker.join();
        }
        bool wasOnline = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            wasOnline = reportedOnline;
            reportedOnline = false;
            for (Lane &lane : lanes) {
                lane.connected = false;
                lane.transmit.clear();
                lane.transmitBytes = 0;
                lane.transmitFrames = 0;
                lane.receive.clear();
                lane.receiveBytes = 0;
                lane.tracks = {};
                lane.txBytes = 0;
                lane.rxBytes = 0;
                lane.txDrops = 0;
                lane.rxDrops = 0;
                lane.tcpRetransmissions = 0;
                lane.tcpRttMs = 0;
                lane.tcpAvailable = false;
                lane.deliveryScheduled = false;
            }
        }
        deliverySpace.notify_all();
        if (wasOnline) {
            QMetaObject::invokeMethod(q, [owner = q] { emit owner->online(false); },
                                      Qt::QueuedConnection);
        }
        if (probeTimer)
            setRelayProbeActive(false);
    }
};

Link::Link(QObject *parent)
    : QObject(parent), d(new Impl(this))
{
}

Link::~Link()
{
    d->stop();
    delete d;
}

void Link::start(QString host, quint16 port, QString token, QString key, bool sideB)
{
    d->stop();
    const QByteArray tokenBytes = token.toLatin1();
    QByteArray keyBytes = key.toLatin1();
    if (host.trimmed().isEmpty() || port == 0 || !validHex(tokenBytes) || !validHex(keyBytes)) {
        keyBytes.fill('\0');
        key.fill(QChar('\0'));
        emit error(QStringLiteral("Link requires a host, non-zero port, and 64-hex token and PSK"));
        return;
    }
    const int socketInitError = initializeSockets();
    if (socketInitError != 0) {
        keyBytes.fill('\0');
        key.fill(QChar('\0'));
        emit error(QStringLiteral("Socket initialization failed (%1)").arg(socketInitError));
        return;
    }
    QByteArray normalizedToken = lowerHex(tokenBytes);
    QByteArray decodedKey = QByteArray::fromHex(keyBytes);
    if (decodedKey.size() != 32) {
        OPENSSL_cleanse(decodedKey.data(), static_cast<std::size_t>(decodedKey.size()));
        keyBytes.fill('\0');
        key.fill(QChar('\0'));
        emit error(QStringLiteral("Invalid 64-hex PSK"));
        return;
    }

    std::array<unsigned char, 32> psk{};
    std::memcpy(psk.data(), decodedKey.constData(), psk.size());
    const QString relayHost = host.trimmed();
    d->relaySnapshot.clear();
    d->relayForwardTotals = {};
    d->relayRetransmissionTotals = {};
    d->relayRetransmissionAvailable = {};
    d->relayCpuTotalMs = 0;
    d->relayLastReply = {};
    d->relayHaveTotals = false;
    d->relayUnread = false;
    d->relayHost = relayHost;
    d->relayPort = port;
    d->relayToken = normalizedToken;
    d->sideB = sideB;
    d->stopping.store(false, std::memory_order_relaxed);
    for (int lane = 0; lane < 2; ++lane) {
        d->lanes[lane].worker = std::thread([impl = d, lane, host = relayHost,
                                             admissionToken = normalizedToken,
                                             workerPsk = psk, sideB, port]() mutable {
            impl->laneMain(lane, host, port, admissionToken, workerPsk, sideB);
            OPENSSL_cleanse(workerPsk.data(), workerPsk.size());
        });
    }
    OPENSSL_cleanse(psk.data(), psk.size());
    OPENSSL_cleanse(decodedKey.data(), static_cast<std::size_t>(decodedKey.size()));
    keyBytes.fill('\0');
    key.fill(QChar('\0'));
}

QVariantMap Link::takeStats()
{
    QVariantMap result;
    std::lock_guard<std::mutex> lock(d->mutex);
    const auto addTrack = [&result](const QString &prefix, Impl::TrackCounters &counters) {
        result.insert(prefix + QStringLiteral("_tx_bytes"), QVariant::fromValue(counters.txBytes));
        result.insert(prefix + QStringLiteral("_rx_bytes"), QVariant::fromValue(counters.rxBytes));
        result.insert(prefix + QStringLiteral("_tx_frames"), QVariant::fromValue(counters.txFrames));
        result.insert(prefix + QStringLiteral("_rx_frames"), QVariant::fromValue(counters.rxFrames));
        counters = {};
    };
    Impl::Lane &audioLane = d->lanes[0];
    Impl::Lane &videoLane = d->lanes[1];
    addTrack(QStringLiteral("voice"), audioLane.tracks[static_cast<int>(Track::Voice)]);
    addTrack(QStringLiteral("system"), audioLane.tracks[static_cast<int>(Track::System)]);
    addTrack(QStringLiteral("video"), videoLane.tracks[static_cast<int>(Track::Video)]);
    result.insert(QStringLiteral("audio_tx_bytes"), QVariant::fromValue(audioLane.txBytes));
    result.insert(QStringLiteral("audio_rx_bytes"), QVariant::fromValue(audioLane.rxBytes));
    result.insert(QStringLiteral("audio_tx_queue_bytes"),
                  QVariant::fromValue(static_cast<quint64>(audioLane.transmitBytes)));
    result.insert(QStringLiteral("audio_tx_queue_frames"),
                  QVariant::fromValue(static_cast<quint64>(audioLane.transmitFrames)));
    result.insert(QStringLiteral("audio_rx_queue_bytes"),
                  QVariant::fromValue(static_cast<quint64>(audioLane.receiveBytes)));
    result.insert(QStringLiteral("audio_rx_queue_frames"),
                  QVariant::fromValue(static_cast<quint64>(audioLane.receive.size())));
    result.insert(QStringLiteral("video_tx_queue_bytes"),
                  QVariant::fromValue(static_cast<quint64>(videoLane.transmitBytes)));
    result.insert(QStringLiteral("video_tx_queue_frames"),
                  QVariant::fromValue(static_cast<quint64>(videoLane.transmitFrames)));
    result.insert(QStringLiteral("video_rx_queue_bytes"),
                  QVariant::fromValue(static_cast<quint64>(videoLane.receiveBytes)));
    result.insert(QStringLiteral("video_rx_queue_frames"),
                  QVariant::fromValue(static_cast<quint64>(videoLane.receive.size())));
    result.insert(QStringLiteral("video_tx_drops"), QVariant::fromValue(videoLane.txDrops));
    result.insert(QStringLiteral("video_rx_drops"), QVariant::fromValue(videoLane.rxDrops));
    if (audioLane.tcpAvailable) {
        result.insert(QStringLiteral("audio_tcp_rtt_ms"), audioLane.tcpRttMs);
        result.insert(QStringLiteral("audio_tcp_retrans"),
                      QVariant::fromValue(audioLane.tcpRetransmissions));
    }
    if (videoLane.tcpAvailable) {
        result.insert(QStringLiteral("video_tcp_rtt_ms"), videoLane.tcpRttMs);
        result.insert(QStringLiteral("video_tcp_retrans"),
                      QVariant::fromValue(videoLane.tcpRetransmissions));
    }
    audioLane.txDrops = 0;
    audioLane.rxDrops = 0;
    audioLane.txBytes = 0;
    audioLane.rxBytes = 0;
    videoLane.txDrops = 0;
    videoLane.rxDrops = 0;
    audioLane.tcpRetransmissions = 0;
    videoLane.tcpRetransmissions = 0;
    if (!d->relaySnapshot.isEmpty()) {
        QVariantMap relay = d->relaySnapshot;
        const bool fresh = d->relayUnread;
        const quint64 ageMs = static_cast<quint64>(
            std::max<std::int64_t>(0,
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - d->relayLastReply).count()));
        relay.insert(QStringLiteral("relay_sample_new"), fresh);
        relay.insert(QStringLiteral("relay_sample_age_ms"), QVariant::fromValue(ageMs));
        if (!fresh) {
            for (const QString &lane : {QStringLiteral("audio"), QStringLiteral("video")}) {
                relay.insert(lane + QStringLiteral("_forward_ab_bytes"), QVariant::fromValue(0ULL));
                relay.insert(lane + QStringLiteral("_forward_ba_bytes"), QVariant::fromValue(0ULL));
                for (const QString &endpoint : {QStringLiteral("a"), QStringLiteral("b")})
                    relay.insert(lane + QLatin1Char('_') + endpoint
                                     + QStringLiteral("_retrans"), 0);
            }
        }
        d->relayUnread = false;
        result.insert(QStringLiteral("relay"), relay);
    }
    return result;
}

void Link::send(Track track, QByteArray payload)
{
    const quint8 trackByte = static_cast<quint8>(track);
    if (!validTrackByte(trackByte)) {
        emit error(QStringLiteral("Invalid packet track"));
        return;
    }
    const int laneIndex = laneForTrack(track);
    const std::size_t maxFrame = maxFrameForTrack(track);
    const std::size_t payloadSize = static_cast<std::size_t>(payload.size());
    if (payloadSize > maxFrame) {
        emit error(QStringLiteral("Packet exceeds the %1-stream frame limit")
                       .arg(laneIndex == 1 ? QStringLiteral("video")
                                          : QStringLiteral("audio")));
        return;
    }

    QByteArray frame(5 + payload.size(), Qt::Uninitialized);
    auto *bytes = reinterpret_cast<unsigned char *>(frame.data());
    bytes[0] = trackByte;
    const auto size32 = static_cast<std::uint32_t>(payload.size());
    bytes[1] = static_cast<unsigned char>((size32 >> 24U) & 0xffU);
    bytes[2] = static_cast<unsigned char>((size32 >> 16U) & 0xffU);
    bytes[3] = static_cast<unsigned char>((size32 >> 8U) & 0xffU);
    bytes[4] = static_cast<unsigned char>(size32 & 0xffU);
    if (!payload.isEmpty())
        std::memcpy(frame.data() + 5, payload.constData(), static_cast<std::size_t>(payload.size()));

    bool accepted = false;
    {
        std::lock_guard<std::mutex> lock(d->mutex);
        Impl::Lane &lane = d->lanes[laneIndex];
        const bool videoStop = laneIndex == 1 && payloadSize == 0;
        const std::size_t limit = laneIndex == 1
            ? (videoStop ? kVideoQueueLimit : kVideoQueueLimit - 5U)
            : kAudioQueueLimit;
        const std::size_t frameLimit = laneIndex == 1
            ? kVideoQueueFrameLimit : kAudioQueueFrameLimit;
        if (!d->stopping.load(std::memory_order_relaxed)) {
            if (laneIndex == 1) {
                while ((lane.transmitBytes + static_cast<std::size_t>(frame.size()) > limit
                        || lane.transmit.size() >= frameLimit)
                       && !lane.transmit.empty()) {
                    Impl::discardOldestVideoFrame(lane);
                }
            }
            if (lane.transmitBytes + static_cast<std::size_t>(frame.size()) <= limit
                && lane.transmit.size() < frameLimit) {
                lane.transmitBytes += static_cast<std::size_t>(frame.size());
                ++lane.transmitFrames;
                lane.transmit.push_back(std::move(frame));
                accepted = true;
            }
            if (!accepted && laneIndex == 1 && payloadSize > 0)
                ++lane.txDrops;
        }
    }
    if (!accepted) {
        emit error(laneIndex == 1
                       ? QStringLiteral("Video transmit queue is full or Link is stopped")
                       : QStringLiteral("Audio/control transmit queue is full or Link is stopped"));
    }
}
