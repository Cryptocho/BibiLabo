#include "session.h"
#include "videosurface.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QSet>
#include <QStringList>
#include <QtGlobal>

#include <cmath>
#include <limits>
#include <utility>

namespace {
constexpr qsizetype kMaxControlPacketBytes = 16 * 1024;

float boundedVolume(float value)
{
    if (!qIsFinite(value))
        return 0.0f;
    return qBound(0.0f, value, 1.0f);
}

QString statusForLane(Link::State state, bool relay)
{
    switch (state) {
    case Link::State::Connecting:
        return relay ? QStringLiteral("连接中转") : QStringLiteral("等待中转");
    case Link::State::RelayUnavailable:
        return relay ? QStringLiteral("中转不可达 · 正在重连")
                     : QStringLiteral("未连接");
    case Link::State::AwaitingAdmission:
        return relay ? QStringLiteral("中转连接中 · 等待确认")
                     : QStringLiteral("等待中转");
    case Link::State::WaitingPeer:
        return relay ? QStringLiteral("中转已连接")
                     : QStringLiteral("等待对方");
    case Link::State::TlsHandshake:
        return relay ? QStringLiteral("中转已响应")
                     : QStringLiteral("TLS握手中");
    case Link::State::Connected:
        return relay ? QStringLiteral("中转已连接")
                     : QStringLiteral("已连接");
    case Link::State::Denied:
        return relay ? QStringLiteral("中转已响应 · 令牌被拒绝")
                     : QStringLiteral("未连接");
    case Link::State::Busy:
        return relay ? QStringLiteral("中转已响应")
                     : QStringLiteral("本端已占用 · 正在重连");
    case Link::State::NoAcknowledgement:
        return relay ? QStringLiteral("中转无确认 · 正在重连")
                     : QStringLiteral("未连接");
    case Link::State::Unsupported:
        return relay ? QStringLiteral("中转不支持状态确认 · 正在重连")
                     : QStringLiteral("未连接");
    case Link::State::RelayDisconnected:
        return relay ? QStringLiteral("中转断开 · 正在重连")
                     : QStringLiteral("对方连接中断 · 正在重连");
    case Link::State::TlsFailed:
        return relay ? QStringLiteral("中转已响应 · 正在重连")
                     : QStringLiteral("TLS握手失败 · 正在重连");
    }
    return QStringLiteral("未知状态");
}

QString combinedStatus(Link::State audio, Link::State video, bool relay)
{
    const QString audioStatus = statusForLane(audio, relay);
    const QString videoStatus = statusForLane(video, relay);
    if (audioStatus == videoStatus)
        return audioStatus;
    return QStringLiteral("音频：%1 · 视频：%2").arg(audioStatus, videoStatus);
}

const QSet<QString> &audioCounters()
{
    static const QSet<QString> keys{
        QStringLiteral("micPcm"), QStringLiteral("micOut"), QStringLiteral("voiceIn"),
        QStringLiteral("voiceDecoded"), QStringLiteral("voiceSink"),
        QStringLiteral("systemPcm"), QStringLiteral("systemOut"),
        QStringLiteral("systemAudioIn"), QStringLiteral("systemAudioDecoded"),
        QStringLiteral("systemAudioSink"), QStringLiteral("systemMonitorPcm")
    };
    return keys;
}

const QSet<QString> &videoCounters()
{
    static const QSet<QString> keys{
        QStringLiteral("video_capture_frames"), QStringLiteral("video_encoded_frames"),
        QStringLiteral("video_tx_packets"), QStringLiteral("video_tx_dropped_packets"),
        QStringLiteral("video_rx_packets"), QStringLiteral("video_decoder_overflow_drops"),
        QStringLiteral("video_decoded_frames"), QStringLiteral("video_decode_queue_drops"),
        QStringLiteral("video_painted_frames")
    };
    return keys;
}

const QSet<QString> &videoBytes()
{
    static const QSet<QString> keys{
        QStringLiteral("video_tx_bytes"), QStringLiteral("video_rx_bytes")
    };
    return keys;
}

const QSet<QString> &linkCounters()
{
    static const QSet<QString> keys{
        QStringLiteral("voice_tx_frames"), QStringLiteral("voice_rx_frames"),
        QStringLiteral("system_tx_frames"), QStringLiteral("system_rx_frames"),
        QStringLiteral("audio_tcp_retrans"), QStringLiteral("video_tx_frames"),
        QStringLiteral("video_rx_frames"), QStringLiteral("video_tcp_retrans"),
        QStringLiteral("video_tx_drops"), QStringLiteral("video_rx_drops")
    };
    return keys;
}

const QSet<QString> &linkBytes()
{
    static const QSet<QString> keys{
        QStringLiteral("voice_tx_bytes"), QStringLiteral("voice_rx_bytes"),
        QStringLiteral("system_tx_bytes"), QStringLiteral("system_rx_bytes"),
        QStringLiteral("audio_tx_bytes"), QStringLiteral("audio_rx_bytes"),
        QStringLiteral("video_tx_bytes"), QStringLiteral("video_rx_bytes")
    };
    return keys;
}

QVariantMap normalize(const QVariantMap &raw, const QSet<QString> &counts,
                      const QSet<QString> &bytes, double seconds,
                      const QString &prefix = {})
{
    QVariantMap result;
    for (auto it = raw.cbegin(); it != raw.cend(); ++it) {
        if (it.key() == QStringLiteral("relay"))
            continue;
        const QString key = prefix + it.key();
        if (bytes.contains(it.key())) {
            const double value = it.value().toDouble() * 8.0 / seconds / 1'000'000.0;
            if (std::isfinite(value))
                result.insert(key + QStringLiteral("_mbps"), value);
        } else if (counts.contains(it.key())) {
            const double value = it.value().toDouble() / seconds;
            if (std::isfinite(value))
                result.insert(key + QStringLiteral("_per_s"), value);
        } else {
            result.insert(key, it.value());
        }
    }
    return result;
}

QVariantMap normalizeRelay(const QVariantMap &raw)
{
    QVariantMap result;
    const bool fresh = raw.value(QStringLiteral("relay_sample_new")).toBool();
    const double interval = raw.value(QStringLiteral("relay_sample_interval_ms")).toDouble() / 1000.0;
    const bool hasInterval = fresh && interval > 0.0;
    for (auto it = raw.cbegin(); it != raw.cend(); ++it) {
        const QString &key = it.key();
        const bool forwardBytes = key.endsWith(QStringLiteral("_bytes"))
            && (key.startsWith(QStringLiteral("audio_forward_"))
                || key.startsWith(QStringLiteral("video_forward_")));
        if (forwardBytes) {
            if (hasInterval) {
                const double value = it.value().toDouble() * 8.0 / interval / 1'000'000.0;
                if (std::isfinite(value))
                    result.insert(key.left(key.size() - 6) + QStringLiteral("_mbps"), value);
            }
        } else if (key.endsWith(QStringLiteral("_retrans"))) {
            if (hasInterval) {
                const double value = it.value().toDouble() / interval;
                if (std::isfinite(value))
                    result.insert(key + QStringLiteral("_per_s"), value);
            }
        } else {
            result.insert(key, it.value());
        }
    }
    return result;
}

const QSet<QString> &peerMetricKeys()
{
    static const QSet<QString> keys = [] {
        QSet<QString> result;
        const QStringList names{
            QStringLiteral("micEnabled"), QStringLiteral("sharingEnabled"),
            QStringLiteral("systemAudioEnabled"), QStringLiteral("voiceVolume"),
            QStringLiteral("systemVolume"), QStringLiteral("viewing"),
            QStringLiteral("micPcm_per_s"),
            QStringLiteral("micOut_per_s"), QStringLiteral("voiceIn_per_s"),
            QStringLiteral("voiceDecoded_per_s"), QStringLiteral("voiceSink_per_s"),
            QStringLiteral("systemPcm_per_s"), QStringLiteral("systemOut_per_s"),
            QStringLiteral("systemAudioIn_per_s"), QStringLiteral("systemAudioDecoded_per_s"),
            QStringLiteral("systemAudioSink_per_s"), QStringLiteral("systemMonitorPcm_per_s"),
            QStringLiteral("micPeak"), QStringLiteral("voicePeak"), QStringLiteral("voiceSinkPeak"),
            QStringLiteral("micActive"), QStringLiteral("micError"), QStringLiteral("voicePlaying"),
            QStringLiteral("voiceError"), QStringLiteral("systemPeak"),
            QStringLiteral("systemAudioPeak"), QStringLiteral("systemAudioSinkPeak"),
            QStringLiteral("systemActive"), QStringLiteral("systemError"),
            QStringLiteral("systemAudioPlaying"), QStringLiteral("systemAudioError"),
            QStringLiteral("systemMonitors"), QStringLiteral("systemMonitorsMuted"),
            QStringLiteral("systemMonitorPeak"), QStringLiteral("systemMonitorAgeMs"),
            QStringLiteral("systemOutAgeMs"), QStringLiteral("systemAudioInAgeMs"),
            QStringLiteral("systemAudioSinkAgeMs"), QStringLiteral("systemAudioVolume"),
            QStringLiteral("systemAudioStreamMuted"), QStringLiteral("systemAudioStreamVolume"),
            QStringLiteral("video_capture_frames_per_s"), QStringLiteral("video_encoded_frames_per_s"),
            QStringLiteral("video_tx_packets_per_s"), QStringLiteral("video_tx_bytes_mbps"),
            QStringLiteral("video_tx_dropped_packets_per_s"), QStringLiteral("video_rx_packets_per_s"),
            QStringLiteral("video_rx_bytes_mbps"), QStringLiteral("video_decoder_overflow_drops_per_s"),
            QStringLiteral("video_decoded_frames_per_s"), QStringLiteral("video_decode_queue_drops_per_s"),
            QStringLiteral("video_painted_frames_per_s"), QStringLiteral("video_capture_width"),
            QStringLiteral("video_capture_height"), QStringLiteral("video_decode_width"),
            QStringLiteral("video_decode_height"), QStringLiteral("video_scale_factor"),
            QStringLiteral("video_viewport_width"), QStringLiteral("video_viewport_height"),
            QStringLiteral("video_display_source_width"), QStringLiteral("video_display_source_height"),
            QStringLiteral("video_display_width"), QStringLiteral("video_display_height"),
            QStringLiteral("video_capture_backlog_frames"), QStringLiteral("video_encoder_target_fps"),
            QStringLiteral("video_encoder_quantizer"), QStringLiteral("video_decode_max_width"),
            QStringLiteral("video_decode_max_height"), QStringLiteral("link_audio_tx_bytes_mbps"),
            QStringLiteral("link_audio_rx_bytes_mbps"), QStringLiteral("link_voice_tx_bytes_mbps"),
            QStringLiteral("link_voice_rx_bytes_mbps"), QStringLiteral("link_voice_tx_frames_per_s"),
            QStringLiteral("link_voice_rx_frames_per_s"), QStringLiteral("link_system_tx_bytes_mbps"),
            QStringLiteral("link_system_rx_bytes_mbps"), QStringLiteral("link_system_tx_frames_per_s"),
            QStringLiteral("link_system_rx_frames_per_s"), QStringLiteral("link_audio_tx_queue_bytes"),
            QStringLiteral("link_audio_tx_queue_frames"), QStringLiteral("link_audio_rx_queue_bytes"),
            QStringLiteral("link_audio_rx_queue_frames"), QStringLiteral("link_audio_tcp_rtt_ms"),
            QStringLiteral("link_audio_tcp_retrans_per_s"), QStringLiteral("link_video_tx_bytes_mbps"),
            QStringLiteral("link_video_rx_bytes_mbps"), QStringLiteral("link_video_tx_frames_per_s"),
            QStringLiteral("link_video_rx_frames_per_s"), QStringLiteral("link_video_tx_queue_bytes"),
            QStringLiteral("link_video_tx_queue_frames"), QStringLiteral("link_video_rx_queue_bytes"),
            QStringLiteral("link_video_rx_queue_frames"), QStringLiteral("link_video_tcp_rtt_ms"),
            QStringLiteral("link_video_tcp_retrans_per_s"), QStringLiteral("link_video_tx_drops_per_s"),
            QStringLiteral("link_video_rx_drops_per_s")
        };
        for (const QString &name : names)
            result.insert(name);
        return result;
    }();
    return keys;
}

bool safeWireNumber(const QString &key, double value)
{
    return std::isfinite(value) && value >= 0.0 && value <= 1'000'000'000.0
        && (key != QStringLiteral("systemAudioStreamVolume") || value <= 1000.0);
}

QVariantMap sanitizedPeerMetrics(const QJsonObject &object)
{
    QVariantMap result;
    for (auto it = object.begin(); it != object.end() && result.size() < 128; ++it) {
        if (!peerMetricKeys().contains(it.key()))
            continue;
        if (it.value().isBool())
            result.insert(it.key(), it.value().toBool());
        else if (it.value().isDouble() && safeWireNumber(it.key(), it.value().toDouble()))
            result.insert(it.key(), it.value().toDouble());
    }
    return result;
}

double valueOr(const QVariantMap &stats, const QString &key, double fallback = 0.0)
{
    const auto it = stats.constFind(key);
    return it == stats.cend() ? fallback : it.value().toDouble();
}

bool flag(const QVariantMap &stats, const QString &key)
{
    return stats.value(key).toBool();
}

QString displayMetric(const QVariantMap &stats, const QString &key, int precision)
{
    const auto it = stats.constFind(key);
    if (it == stats.cend())
        return QStringLiteral("—");
    bool ok = false;
    const double value = it.value().toDouble(&ok);
    return ok && std::isfinite(value)
        ? QString::number(value, 'f', precision) : QStringLiteral("—");
}

QString displayMegabytes(const QVariantMap &stats, const QString &key)
{
    const auto it = stats.constFind(key);
    if (it == stats.cend())
        return QStringLiteral("—");
    bool ok = false;
    const double value = it.value().toDouble(&ok);
    return ok && std::isfinite(value)
        ? QString::number(value / 1'000'000.0, 'f', 1) : QStringLiteral("—");
}
}

Session::Session(QString host, quint16 port, QString token, QString key, bool sideB,
                 QObject *parent)
    : QObject(parent), link_(this), video_(this), audio_(this),
      identity_(sideB ? QStringLiteral("B端") : QStringLiteral("A端"))
{
    connect(&link_, &Link::online, this, &Session::setOnline);
    connect(&link_, &Link::laneState, this, &Session::setLaneState);
    connect(&link_, &Link::error, this, &Session::setError);
    connect(&link_, &Link::received, this, [this](Track track, QByteArray packet) {
        switch (track) {
        case Track::Control:
            handleControl(std::move(packet));
            break;
        case Track::Video:
            if (packet.isEmpty()) {
                video_.receive({});
                setViewing(false);
                if (!frame_.isNull()) {
                    frame_ = {};
                    emit frameChanged();
                }
            } else {
                video_.receive(std::move(packet));
            }
            break;
        case Track::Voice:
        case Track::System:
            audio_.receive(track, std::move(packet));
            break;
        }
    });

    connect(&video_, &Video::error, this, [this](const QString &message) {
        setError(message);
    });
    connect(&video_, &Video::sending, this, [this](bool sending) {
        setSharingState(sending && online_);
        if (!sending && shareHasSentFrame_) {
            // Keep the stop marker behind all encoded frames in Link's video lane.
            if (online_)
                link_.send(Track::Video, {});
            shareHasSentFrame_ = false;
        }
    });
    connect(&video_, &Video::packet, this, [this](QByteArray packet) {
        if (!online_ || !sharing_ || packet.isEmpty())
            return;
        link_.send(Track::Video, packet);
        shareHasSentFrame_ = true;
    });
    connect(&video_, &Video::frame, this, [this](QImage image) {
        if (frame_.cacheKey() == image.cacheKey())
            return;
        frame_ = std::move(image);
        emit frameChanged();
        setViewing(!frame_.isNull());
    });

    connect(&audio_, &Audio::error, this, [this](const QString &message) {
        if (message.startsWith(QStringLiteral("麦克风：")))
            setMicState(false);
        else if (message.startsWith(QStringLiteral("系统声音：")))
            setSystemAudioState(false);
        setError(message);
    });
    connect(&audio_, &Audio::packet, this, [this](Track track, QByteArray packet) {
        if (online_)
            link_.send(track, std::move(packet));
    });
    connect(&audio_, &Audio::level, this, &Session::setLevel);

    statsClock_.start();
    statsTimer_.setInterval(1000);
    connect(&statsTimer_, &QTimer::timeout, this, &Session::sampleStats);
    statsTimer_.start();
    audio_.volume(voiceVolume_, systemVolume_);
    link_.start(std::move(host), port, std::move(token), std::move(key), sideB);
}

bool Session::online() const { return online_; }
QString Session::identity() const { return identity_; }
QString Session::relayStatus() const
{
    return combinedStatus(laneStates_[0], laneStates_[1], true);
}
QString Session::peerStatus() const
{
    return combinedStatus(laneStates_[0], laneStates_[1], false);
}
QString Session::connectionSummary() const
{
    if (online_)
        return identity_ + QStringLiteral(" · 已连接");
    const auto has = [this](Link::State state) {
        return laneStates_[0] == state || laneStates_[1] == state;
    };
    const bool peerReached = has(Link::State::TlsHandshake)
        || has(Link::State::Connected);
    const bool waitingPeer = has(Link::State::WaitingPeer);
    const bool failed = has(Link::State::Denied) || has(Link::State::Busy)
        || has(Link::State::NoAcknowledgement) || has(Link::State::Unsupported)
        || has(Link::State::RelayUnavailable) || has(Link::State::RelayDisconnected)
        || has(Link::State::TlsFailed);
    if (failed && (peerReached || waitingPeer))
        return identity_ + QStringLiteral(" · 部分连接");
    if (has(Link::State::Denied))
        return identity_ + QStringLiteral(" · 令牌被拒绝");
    if (has(Link::State::Busy))
        return identity_ + QStringLiteral(" · 本端已占用");
    if (has(Link::State::Unsupported))
        return identity_ + QStringLiteral(" · 中转版本较旧");
    if (has(Link::State::NoAcknowledgement))
        return identity_ + QStringLiteral(" · 中转无确认");
    if (has(Link::State::TlsFailed))
        return identity_ + QStringLiteral(" · TLS失败，正在重连");
    if (has(Link::State::RelayUnavailable) || has(Link::State::RelayDisconnected))
        return identity_ + QStringLiteral(" · 中转正在重连");
    if (peerReached)
        return identity_ + QStringLiteral(" · 对方已到");
    if (waitingPeer)
        return identity_ + QStringLiteral(" · 等待对方");
    return identity_ + QStringLiteral(" · 连接中转");
}
bool Session::mic() const { return mic_; }
bool Session::sharing() const { return sharing_; }
bool Session::systemAudio() const { return systemAudio_; }
bool Session::viewing() const { return viewing_; }
float Session::level() const { return level_; }
float Session::voiceVolume() const { return voiceVolume_; }
float Session::systemVolume() const { return systemVolume_; }
QVariantMap Session::localStats() const { return localStats_; }
QVariantMap Session::peerStats() const { return peerStats_; }
QVariantMap Session::relayStats() const { return relayStats_; }
QString Session::diagnosticHint() const { return diagnosticHint_; }
QString Session::error() const { return error_; }
QImage Session::frame() const { return frame_; }

void Session::setMic(bool enabled)
{
    if (enabled && !online_) {
        setError(QStringLiteral("连接尚未建立，无法开启麦克风。"));
        return;
    }
    if (mic_ == enabled)
        return;
    setMicState(enabled);
    audio_.mic(enabled);
}

void Session::setSharing(bool enabled)
{
    if (enabled && !online_) {
        setError(QStringLiteral("连接尚未建立，无法开始共享画面。"));
        return;
    }
    if (sharing_ == enabled)
        return;

    setSharingState(enabled);
    video_.share(enabled);
}

void Session::setSystemAudio(bool enabled)
{
    if (enabled && !online_) {
        setError(QStringLiteral("连接尚未建立，无法开启系统声音。"));
        return;
    }
    if (systemAudio_ == enabled)
        return;
    setSystemAudioState(enabled);
    audio_.systemAudio(enabled);
}

void Session::setVoiceVolume(float volume)
{
    volume = boundedVolume(volume);
    if (qFuzzyCompare(voiceVolume_ + 1.0f, volume + 1.0f))
        return;
    voiceVolume_ = volume;
    audio_.volume(voiceVolume_, systemVolume_);
    emit voiceVolumeChanged();
}

void Session::setSystemVolume(float volume)
{
    volume = boundedVolume(volume);
    if (qFuzzyCompare(systemVolume_ + 1.0f, volume + 1.0f))
        return;
    systemVolume_ = volume;
    audio_.volume(voiceVolume_, systemVolume_);
    emit systemVolumeChanged();
}

void Session::dismissError()
{
    setError({});
}

void Session::setOnline(bool online)
{
    if (online_ == online)
        return;
    online_ = online;
    emit onlineChanged();
    emit connectionStatusChanged();

    if (!online) {
        clearRemoteStats();
        if (sharing_)
            video_.share(false);
        setSharingState(false);
        if (mic_)
            audio_.mic(false);
        setMicState(false);
        if (systemAudio_)
            audio_.systemAudio(false);
        setSystemAudioState(false);
        video_.receive({});
        setViewing(false);
        if (!frame_.isNull()) {
            frame_ = {};
            emit frameChanged();
        }
    } else {
        clearRemoteStats();
    }
}

void Session::setLaneState(int lane, Link::State state)
{
    if (lane < 0 || lane >= 2)
        return;
    if (laneStates_[lane] == state)
        return;
    laneStates_[lane] = state;
    emit connectionStatusChanged();
}

void Session::setMicState(bool enabled)
{
    if (mic_ == enabled)
        return;
    mic_ = enabled;
    emit micChanged();
}

void Session::setSharingState(bool enabled)
{
    if (sharing_ == enabled)
        return;
    sharing_ = enabled;
    emit sharingChanged();
}

void Session::setSystemAudioState(bool enabled)
{
    if (systemAudio_ == enabled)
        return;
    systemAudio_ = enabled;
    emit systemAudioChanged();
}

void Session::setViewing(bool viewing)
{
    if (viewing_ == viewing)
        return;
    viewing_ = viewing;
    emit viewingChanged();
}

void Session::setLevel(float level)
{
    level = boundedVolume(level);
    if (qFuzzyCompare(level_ + 1.0f, level + 1.0f))
        return;
    level_ = level;
    emit levelChanged();
}

void Session::setError(QString message)
{
    if (error_ == message)
        return;
    error_ = std::move(message);
    emit errorChanged();
}

void Session::sampleStats()
{
    const qint64 now = statsClock_.elapsed();
    const double seconds = lastStatsSampleAtMs_ < 0
        ? 1.0 : qMax(0.1, (now - lastStatsSampleAtMs_) / 1000.0);
    lastStatsSampleAtMs_ = now;
    const bool peerExpired = peerStatsReceivedAtMs_ >= 0 && now - peerStatsReceivedAtMs_ > 3000;
    if (peerExpired) {
        peerStats_.clear();
        peerStatsReceivedAtMs_ = -1;
    }

    const QVariantMap rawAudio = audio_.takeStats();
    QVariantMap rawVideo = video_.takeStats();
    const QVariantMap surface = VideoSurface::takeStats();
    for (auto it = surface.cbegin(); it != surface.cend(); ++it)
        rawVideo.insert(it.key(), it.value());
    if (!viewing_ || rawVideo.value(QStringLiteral("video_display_source_width")).toDouble() <= 0.0)
        rawVideo.remove(QStringLiteral("video_scale_factor"));
    const QVariantMap rawLink = link_.takeStats();
    const QVariantMap rawRelay = rawLink.value(QStringLiteral("relay")).toMap();

    QVariantMap local = normalize(rawAudio, audioCounters(), {}, seconds);
    const QVariantMap video = normalize(rawVideo, videoCounters(), videoBytes(), seconds);
    const QVariantMap link = normalize(rawLink, linkCounters(), linkBytes(), seconds,
                                       QStringLiteral("link_"));
    for (auto it = video.cbegin(); it != video.cend(); ++it)
        local.insert(it.key(), it.value());
    for (auto it = link.cbegin(); it != link.cend(); ++it)
        local.insert(it.key(), it.value());
    local.insert(QStringLiteral("micEnabled"), mic_);
    local.insert(QStringLiteral("sharingEnabled"), sharing_);
    local.insert(QStringLiteral("systemAudioEnabled"), systemAudio_);
    local.insert(QStringLiteral("viewing"), viewing_);
    local.insert(QStringLiteral("voiceVolume"), voiceVolume_);
    local.insert(QStringLiteral("systemVolume"), systemVolume_);
    if (peerRttMs_ >= 0.0 && peerRttUpdatedAtMs_ >= 0 && now - peerRttUpdatedAtMs_ <= 3000)
        local.insert(QStringLiteral("peerRttMs"), peerRttMs_);
    else {
        local.remove(QStringLiteral("peerRttMs"));
        peerRttMs_ = -1.0;
        peerRttUpdatedAtMs_ = -1;
    }
    if (peerStatsReceivedAtMs_ >= 0)
        local.insert(QStringLiteral("peerStatsAgeMs"), qMax<qint64>(0, now - peerStatsReceivedAtMs_));
    else
        local.remove(QStringLiteral("peerStatsAgeMs"));

    bool mapsChanged = peerExpired || localStats_ != local;
    localStats_ = std::move(local);
    QVariantMap relay;
    if (!rawRelay.isEmpty()) {
        relay = normalizeRelay(rawRelay);
        if (!rawRelay.value(QStringLiteral("relay_sample_new")).toBool()) {
            for (auto it = relayStats_.cbegin(); it != relayStats_.cend(); ++it) {
                const bool cachedRate = it.key().startsWith(QStringLiteral("audio_forward_"))
                    || it.key().startsWith(QStringLiteral("video_forward_"))
                    || it.key().endsWith(QStringLiteral("_retrans_per_s"));
                if (cachedRate && !relay.contains(it.key()))
                    relay.insert(it.key(), it.value());
            }
        }
    }
    if (relayStats_ != relay) {
        relayStats_ = relay;
        mapsChanged = true;
    }
    if (online_) {
        pendingPingNonce_ = pendingPingNonce_ >= static_cast<quint32>(std::numeric_limits<int>::max())
            ? 1 : pendingPingNonce_ + 1;
        const std::size_t slot = pendingPingNonce_ % recentPingNonces_.size();
        recentPingNonces_[slot] = pendingPingNonce_;
        recentPingTimes_[slot] = now;
        QJsonObject metrics;
        for (auto it = localStats_.cbegin(); it != localStats_.cend(); ++it) {
            if (!peerMetricKeys().contains(it.key()))
                continue;
            const QVariant value = it.value();
            if (value.metaType().id() == QMetaType::Bool) {
                metrics.insert(it.key(), value.toBool());
            } else {
                bool ok = false;
                const double number = value.toDouble(&ok);
                if (ok && safeWireNumber(it.key(), number))
                    metrics.insert(it.key(), number);
            }
        }
        QJsonObject message;
        message.insert(QStringLiteral("v"), 1);
        message.insert(QStringLiteral("kind"), QStringLiteral("snapshot"));
        message.insert(QStringLiteral("nonce"), static_cast<int>(pendingPingNonce_));
        message.insert(QStringLiteral("metrics"), metrics);
        const QByteArray packet = QJsonDocument(message).toJson(QJsonDocument::Compact);
        if (packet.size() <= kMaxControlPacketBytes)
            link_.send(Track::Control, packet);
        else {
            recentPingNonces_[slot] = 0;
            recentPingTimes_[slot] = -1;
        }
    }

    const QString oldHint = diagnosticHint_;
    updateDiagnosticHint();
    if (mapsChanged || oldHint != diagnosticHint_)
        emit statsChanged();
}

void Session::handleControl(QByteArray packet)
{
    if (!online_ || packet.isEmpty() || packet.size() > kMaxControlPacketBytes)
        return;
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(packet, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject())
        return;
    const QJsonObject message = doc.object();
    if (message.value(QStringLiteral("v")).toInt() != 1)
        return;
    const QJsonValue nonceValue = message.value(QStringLiteral("nonce"));
    if (!nonceValue.isDouble())
        return;
    const double rawNonce = nonceValue.toDouble();
    if (rawNonce < 1 || rawNonce > std::numeric_limits<int>::max()
        || std::floor(rawNonce) != rawNonce)
        return;
    const int nonce = static_cast<int>(rawNonce);
    const QString kind = message.value(QStringLiteral("kind")).toString();
    const qint64 now = statsClock_.elapsed();

    if (kind == QStringLiteral("snapshot")) {
        const QJsonValue metrics = message.value(QStringLiteral("metrics"));
        if (!metrics.isObject() || metrics.toObject().size() > 128)
            return;
        QVariantMap peer = sanitizedPeerMetrics(metrics.toObject());
        if (!flag(peer, QStringLiteral("viewing"))
            || valueOr(peer, QStringLiteral("video_display_source_width")) <= 0.0)
            peer.remove(QStringLiteral("video_scale_factor"));
        const bool changed = peer != peerStats_;
        peerStats_ = peer;
        peerStatsReceivedAtMs_ = now;
        QJsonObject pong;
        pong.insert(QStringLiteral("v"), 1);
        pong.insert(QStringLiteral("kind"), QStringLiteral("pong"));
        pong.insert(QStringLiteral("nonce"), nonce);
        const QByteArray response = QJsonDocument(pong).toJson(QJsonDocument::Compact);
        link_.send(Track::Control, response);
        updateDiagnosticHint();
        if (changed)
            emit statsChanged();
    } else if (kind == QStringLiteral("pong")) {
        const std::size_t slot = static_cast<quint32>(nonce) % recentPingNonces_.size();
        if (recentPingNonces_[slot] != static_cast<quint32>(nonce) || recentPingTimes_[slot] < 0)
            return;
        peerRttMs_ = qMax<qint64>(0, now - recentPingTimes_[slot]);
        peerRttUpdatedAtMs_ = now;
        recentPingNonces_[slot] = 0;
        recentPingTimes_[slot] = -1;
        localStats_.insert(QStringLiteral("peerRttMs"), peerRttMs_);
        updateDiagnosticHint();
        emit statsChanged();
    }
}

void Session::clearRemoteStats()
{
    const bool changed = !peerStats_.isEmpty() || !relayStats_.isEmpty()
        || localStats_.contains(QStringLiteral("peerRttMs"))
        || localStats_.contains(QStringLiteral("peerStatsAgeMs"));
    peerStats_.clear();
    relayStats_.clear();
    peerStatsReceivedAtMs_ = -1;
    recentPingNonces_.fill(0);
    recentPingTimes_.fill(-1);
    peerRttMs_ = -1.0;
    peerRttUpdatedAtMs_ = -1;
    localStats_.remove(QStringLiteral("peerRttMs"));
    localStats_.remove(QStringLiteral("peerStatsAgeMs"));
    updateDiagnosticHint();
    if (changed)
        emit statsChanged();
}

void Session::updateDiagnosticHint()
{
    if (!online_) {
        diagnosticHint_ = QStringLiteral("尚未连接；端到端诊断数据会在连接建立后更新。");
        return;
    }

    QStringList hints;
    const auto monitorCheck = [&hints](const QVariantMap &stats, const QString &who) {
        if (!flag(stats, QStringLiteral("systemAudioEnabled")))
            return;
        const double monitors = valueOr(stats, QStringLiteral("systemMonitors"), -1.0);
        const double muted = valueOr(stats, QStringLiteral("systemMonitorsMuted"), -1.0);
        const double monitorPcm = valueOr(stats, QStringLiteral("systemMonitorPcm_per_s"), -1.0);
        const double capturedPeak = valueOr(stats, QStringLiteral("systemMonitorPeak"), -1.0);
        const double mixedPcm = valueOr(stats, QStringLiteral("systemPcm_per_s"), -1.0);
        const double mixedPeak = valueOr(stats, QStringLiteral("systemPeak"), -1.0);
        const double outPackets = valueOr(stats, QStringLiteral("systemOut_per_s"), -1.0);

        if (flag(stats, QStringLiteral("systemError"))) {
            hints.append(QStringLiteral("%1系统声音采集/监视路径报告错误（仅状态码，不含错误详情）。").arg(who));
        } else if (monitors > 0.0 && muted >= monitors) {
            hints.append(QStringLiteral("%1已监视系统播放流均静音或音量为零。").arg(who));
        } else if (monitors == 0.0 && monitorPcm == 0.0) {
            hints.append(QStringLiteral("%1系统声音共享已开，但没有可捕获的播放流；请确认有系统声音正在播放。").arg(who));
        } else if (monitorPcm > 0.0 && capturedPeak > 0.005
                   && mixedPcm >= 0.0 && mixedPeak >= 0.0
                   && mixedPcm > 0.0 && mixedPeak < 0.003) {
            hints.append(QStringLiteral("%1采集到系统播放 PCM（峰值 %2），但混音后峰值仅 %3；问题更靠近混音/编码输入，不是麦克风。")
                             .arg(who)
                             .arg(capturedPeak, 0, 'f', 3)
                             .arg(mixedPeak, 0, 'f', 3));
        } else if (mixedPcm > 0.0 && mixedPeak > 0.005 && outPackets <= 0.0) {
            hints.append(QStringLiteral("%1混音后系统声音仍有峰值 %2，但没有系统音频包输出。")
                             .arg(who).arg(mixedPeak, 0, 'f', 3));
        } else if (monitorPcm == 0.0 && monitors > 0.0) {
            hints.append(QStringLiteral("%1本秒没有新的系统播放 PCM；可能正在静音或没有声音，单独这一项不能判定故障。").arg(who));
        }
    };
    monitorCheck(localStats_, QStringLiteral("本端"));
    monitorCheck(peerStats_, QStringLiteral("对端"));

    const auto receiveCheck = [&hints](const QVariantMap &stats, const QString &who) {
        const double packets = valueOr(stats, QStringLiteral("systemAudioIn_per_s"), -1.0);
        const double decoded = valueOr(stats, QStringLiteral("systemAudioDecoded_per_s"), -1.0);
        const double sink = valueOr(stats, QStringLiteral("systemAudioSink_per_s"), -1.0);
        const double decodedPeak = valueOr(stats, QStringLiteral("systemAudioPeak"), -1.0);
        const double sinkPeak = valueOr(stats, QStringLiteral("systemAudioSinkPeak"), -1.0);
        if (flag(stats, QStringLiteral("systemAudioStreamMuted"))) {
            hints.append(QStringLiteral("%1系统音频 OS 播放流处于静音；若此端应听到对端系统声，请解除静音。").arg(who));
        }
        if (packets > 0.0 && decoded <= 0.0) {
            hints.append(QStringLiteral("%1收到系统音频包，但本秒没有解码 PCM；检查该端解码器状态。").arg(who));
        } else if (decoded > 0.0 && decodedPeak > 0.005 && sinkPeak >= 0.0 && sinkPeak < 0.003) {
            const double appVolume = valueOr(stats, QStringLiteral("systemAudioVolume"), -1.0);
            const double osVolume = valueOr(stats, QStringLiteral("systemAudioStreamVolume"), -1.0);
            if (flag(stats, QStringLiteral("systemAudioStreamMuted")) || osVolume == 0.0) {
                hints.append(QStringLiteral("%1已解码系统音频（峰值 %2），但 OS 播放流静音/音量为零。")
                                 .arg(who).arg(decodedPeak, 0, 'f', 3));
            } else if (appVolume == 0.0) {
                hints.append(QStringLiteral("%1解码峰值为 %2，但 BibiLabo 系统音频播放音量为零。")
                                 .arg(who).arg(decodedPeak, 0, 'f', 3));
            } else if (sink <= 0.0) {
                hints.append(QStringLiteral("%1解码峰值为 %2，但没有播放 sink 输出。")
                                 .arg(who).arg(decodedPeak, 0, 'f', 3));
            } else {
                hints.append(QStringLiteral("%1解码峰值为 %2、音量后峰值为 %3；声音在播放输出阶段显著变弱。")
                                 .arg(who).arg(decodedPeak, 0, 'f', 3).arg(sinkPeak, 0, 'f', 3));
            }
        } else if (packets > 0.0 && flag(stats, QStringLiteral("systemAudioError"))) {
            hints.append(QStringLiteral("%1收到系统音频，但播放/解码路径报告错误（详情仅该端本地可见）。").arg(who));
        }
    };
    receiveCheck(localStats_, QStringLiteral("本端"));
    receiveCheck(peerStats_, QStringLiteral("对端"));

    const auto senderCheck = [&hints](const QVariantMap &sender, const QVariantMap &receiver,
                                      const QString &who) {
        if (!flag(sender, QStringLiteral("systemAudioEnabled")))
            return;
        const double out = valueOr(sender, QStringLiteral("systemOut_per_s"), -1.0);
        const double tx = valueOr(sender, QStringLiteral("link_system_tx_frames_per_s"), -1.0);
        const double received = valueOr(receiver, QStringLiteral("systemAudioIn_per_s"), -1.0);
        const double mixedPeak = valueOr(sender, QStringLiteral("systemPeak"));
        if (out > 0.0 && mixedPeak > 0.005 && tx == 0.0) {
            hints.append(QStringLiteral("%1有系统混音编码输出（%2 包/秒），但该端 Link 未报告系统发送帧。")
                             .arg(who).arg(out, 0, 'f', 1));
        } else if (tx > 0.0 && mixedPeak > 0.005 && received == 0.0) {
            hints.append(QStringLiteral("%1报告系统音频发送 %2 帧/秒，接收端未报告收到；结合双方 Link/中转指标，不能只凭此指认中转。")
                             .arg(who).arg(tx, 0, 'f', 1));
        }
    };
    senderCheck(localStats_, peerStats_, QStringLiteral("本端"));
    senderCheck(peerStats_, localStats_, QStringLiteral("对端"));

    const double txDrops = valueOr(localStats_, QStringLiteral("video_tx_dropped_packets_per_s"));
    const double captureBacklog = valueOr(localStats_, QStringLiteral("video_capture_backlog_frames"));
    const double localTxQueue = valueOr(localStats_, QStringLiteral("link_video_tx_queue_bytes"));
    const double peerTxQueue = valueOr(peerStats_, QStringLiteral("link_video_tx_queue_bytes"));
    const double localRxQueue = valueOr(localStats_, QStringLiteral("link_video_rx_queue_bytes"));
    const double peerRxQueue = valueOr(peerStats_, QStringLiteral("link_video_rx_queue_bytes"));
    if (sharing_ && (txDrops > 0.0 || captureBacklog > 0.0)) {
        hints.append(QStringLiteral("本端视频采集/发送前有丢包或积压（drop %1/s，backlog %2 帧）。")
                         .arg(txDrops, 0, 'f', 1).arg(captureBacklog, 0, 'f', 0));
    }
    const double peerTxDrops = valueOr(peerStats_, QStringLiteral("video_tx_dropped_packets_per_s"));
    const double peerCaptureBacklog = valueOr(peerStats_, QStringLiteral("video_capture_backlog_frames"));
    if (flag(peerStats_, QStringLiteral("sharingEnabled"))
        && (peerTxDrops > 0.0 || peerCaptureBacklog > 0.0)) {
        hints.append(QStringLiteral("对端视频采集/发送前有丢包或积压（drop %1/s，backlog %2 帧）。")
                         .arg(peerTxDrops, 0, 'f', 1).arg(peerCaptureBacklog, 0, 'f', 0));
    }
    if (localTxQueue > 1'000'000.0 || peerTxQueue > 1'000'000.0
        || localRxQueue > 1'000'000.0 || peerRxQueue > 1'000'000.0) {
        hints.append(QStringLiteral("客户端视频队列积压：本端 tx/rx %1/%2 MB，对端 tx/rx %3/%4 MB；可据方向看发送端或接收端。")
                         .arg(displayMegabytes(localStats_, QStringLiteral("link_video_tx_queue_bytes")))
                         .arg(displayMegabytes(localStats_, QStringLiteral("link_video_rx_queue_bytes")))
                         .arg(displayMegabytes(peerStats_, QStringLiteral("link_video_tx_queue_bytes")))
                         .arg(displayMegabytes(peerStats_, QStringLiteral("link_video_rx_queue_bytes"))));
    }
    const double peerDecodeDrops = valueOr(peerStats_, QStringLiteral("video_decoder_overflow_drops_per_s"));
    const double peerPresentDrops = valueOr(peerStats_, QStringLiteral("video_decode_queue_drops_per_s"));
    const double localDecodeDrops = valueOr(localStats_, QStringLiteral("video_decoder_overflow_drops_per_s"));
    const double localPresentDrops = valueOr(localStats_, QStringLiteral("video_decode_queue_drops_per_s"));
    if (peerDecodeDrops > 0.0 || peerPresentDrops > 0.0) {
        hints.append(QStringLiteral("对端视频解码/呈现队列丢帧 %1/%2 帧/秒。")
                         .arg(peerDecodeDrops, 0, 'f', 1).arg(peerPresentDrops, 0, 'f', 1));
    }
    if (localDecodeDrops > 0.0 || localPresentDrops > 0.0) {
        hints.append(QStringLiteral("本端视频解码/呈现队列丢帧 %1/%2 帧/秒。")
                         .arg(localDecodeDrops, 0, 'f', 1).arg(localPresentDrops, 0, 'f', 1));
    }
    const double localScale = valueOr(localStats_, QStringLiteral("video_scale_factor"), -1.0);
    const bool localHasFrame = viewing_
        && valueOr(localStats_, QStringLiteral("video_display_source_width")) > 0.0;
    if (localHasFrame && localScale >= 0.0 && localScale < 0.75) {
        hints.append(QStringLiteral("本端显示缩放比为 %1；这是窗口适配比例，不等同发送分辨率不足。")
                         .arg(localScale, 0, 'f', 2));
    }
    const double peerScale = valueOr(peerStats_, QStringLiteral("video_scale_factor"), -1.0);
    const bool peerHasFrame = flag(peerStats_, QStringLiteral("viewing"))
        && valueOr(peerStats_, QStringLiteral("video_display_source_width")) > 0.0;
    if (peerHasFrame && peerScale >= 0.0 && peerScale < 0.75) {
        hints.append(QStringLiteral("对端显示缩放比为 %1；这是对端窗口适配，不等同发送分辨率不足。")
                         .arg(peerScale, 0, 'f', 2));
    }

    const double aVideoQueue = valueOr(relayStats_, QStringLiteral("video_a_send_queue_bytes"));
    const double bVideoQueue = valueOr(relayStats_, QStringLiteral("video_b_send_queue_bytes"));
    if (aVideoQueue > 1'000'000.0 || bVideoQueue > 1'000'000.0) {
        hints.append(QStringLiteral("中转视频发送队列积压：发往 A/B 为 %1/%2 MB；可能是中转转发或对应接收端排空慢，需对照两端 client queue。")
                         .arg(aVideoQueue / 1'000'000.0, 0, 'f', 1)
                         .arg(bVideoQueue / 1'000'000.0, 0, 'f', 1));
    }
    const double aVideoRetrans = valueOr(relayStats_, QStringLiteral("video_a_retrans_per_s"));
    const double bVideoRetrans = valueOr(relayStats_, QStringLiteral("video_b_retrans_per_s"));
    const double aVideoRtt = valueOr(relayStats_, QStringLiteral("video_a_rtt_ms"), -1.0);
    const double bVideoRtt = valueOr(relayStats_, QStringLiteral("video_b_rtt_ms"), -1.0);
    if (aVideoRetrans > 0.2 || bVideoRetrans > 0.2) {
        hints.append(QStringLiteral("中转观测到视频 TCP 重传 A/B %1/%2 次/秒；提示对应端到中转的路径，不能单独证明服务器故障。")
                         .arg(displayMetric(relayStats_, QStringLiteral("video_a_retrans_per_s"), 1))
                         .arg(displayMetric(relayStats_, QStringLiteral("video_b_retrans_per_s"), 1)));
    } else if (aVideoRtt > 250.0 || bVideoRtt > 250.0) {
        hints.append(QStringLiteral("中转观测到 A/B 视频连接 RTT %1/%2 ms；这是中转 socket 侧观测，需结合 client RTT/重传，不能单独归因。")
                         .arg(displayMetric(relayStats_, QStringLiteral("video_a_rtt_ms"), 0))
                         .arg(displayMetric(relayStats_, QStringLiteral("video_b_rtt_ms"), 0)));
    }
    const double localVideoRtt = valueOr(localStats_, QStringLiteral("link_video_tcp_rtt_ms"));
    const double peerVideoRtt = valueOr(peerStats_, QStringLiteral("link_video_tcp_rtt_ms"));
    const double localVideoRetrans = valueOr(localStats_, QStringLiteral("link_video_tcp_retrans_per_s"));
    const double peerVideoRetrans = valueOr(peerStats_, QStringLiteral("link_video_tcp_retrans_per_s"));
    if (localVideoRtt > 250.0 || peerVideoRtt > 250.0
        || localVideoRetrans > 0.2 || peerVideoRetrans > 0.2) {
        hints.append(QStringLiteral("客户端到中转的 video TCP 本端/对端 RTT %1/%2 ms、重传 %3/%4/s；端点侧计数可能受 TUN/代理路由影响。")
                         .arg(displayMetric(localStats_, QStringLiteral("link_video_tcp_rtt_ms"), 0))
                         .arg(displayMetric(peerStats_, QStringLiteral("link_video_tcp_rtt_ms"), 0))
                         .arg(displayMetric(localStats_, QStringLiteral("link_video_tcp_retrans_per_s"), 1))
                         .arg(displayMetric(peerStats_, QStringLiteral("link_video_tcp_retrans_per_s"), 1)));
    }
    const double aAudioQueue = valueOr(relayStats_, QStringLiteral("audio_a_send_queue_bytes"));
    const double bAudioQueue = valueOr(relayStats_, QStringLiteral("audio_b_send_queue_bytes"));
    if (aAudioQueue > 1'000'000.0 || bAudioQueue > 1'000'000.0) {
        hints.append(QStringLiteral("中转共享音频发送队列（voice+system）发往 A/B 为 %1/%2 MB；不能单独归因系统声音。")
                         .arg(displayMegabytes(relayStats_, QStringLiteral("audio_a_send_queue_bytes")))
                         .arg(displayMegabytes(relayStats_, QStringLiteral("audio_b_send_queue_bytes"))));
    }
    const double localAudioRtt = valueOr(localStats_, QStringLiteral("link_audio_tcp_rtt_ms"));
    const double peerAudioRtt = valueOr(peerStats_, QStringLiteral("link_audio_tcp_rtt_ms"));
    const double localAudioRetrans = valueOr(localStats_, QStringLiteral("link_audio_tcp_retrans_per_s"));
    const double peerAudioRetrans = valueOr(peerStats_, QStringLiteral("link_audio_tcp_retrans_per_s"));
    if (localAudioRtt > 250.0 || peerAudioRtt > 250.0
        || localAudioRetrans > 0.2 || peerAudioRetrans > 0.2) {
        hints.append(QStringLiteral("客户端到中转的共享音频 TCP 本端/对端 RTT %1/%2 ms、重传 %3/%4/s（voice+system 共用；路由可能受 TUN/代理影响）。")
                         .arg(displayMetric(localStats_, QStringLiteral("link_audio_tcp_rtt_ms"), 0))
                         .arg(displayMetric(peerStats_, QStringLiteral("link_audio_tcp_rtt_ms"), 0))
                         .arg(displayMetric(localStats_, QStringLiteral("link_audio_tcp_retrans_per_s"), 1))
                         .arg(displayMetric(peerStats_, QStringLiteral("link_audio_tcp_retrans_per_s"), 1)));
    }
    const double aAudioRtt = valueOr(relayStats_, QStringLiteral("audio_a_rtt_ms"), -1.0);
    const double bAudioRtt = valueOr(relayStats_, QStringLiteral("audio_b_rtt_ms"), -1.0);
    if (aAudioRtt > 250.0 || bAudioRtt > 250.0) {
        hints.append(QStringLiteral("中转观测到 A/B 共享音频连接 RTT %1/%2 ms（voice+system 共用，属于服务端 socket 侧观测）。")
                         .arg(displayMetric(relayStats_, QStringLiteral("audio_a_rtt_ms"), 0))
                         .arg(displayMetric(relayStats_, QStringLiteral("audio_b_rtt_ms"), 0)));
    }
    const double cpu = valueOr(relayStats_, QStringLiteral("relay_cpu_percent"), -1.0);
    if (cpu >= 80.0) {
        hints.append(QStringLiteral("中转进程 CPU 约 %1%；有服务端处理压力迹象，但仍需与队列及两端指标合看。")
                         .arg(cpu, 0, 'f', 0));
    }

    if (hints.isEmpty()) {
        diagnosticHint_ = peerStats_.isEmpty()
            ? QStringLiteral("等待对端诊断快照；单个低峰值/低码率不能区分采集、网络或播放问题。")
            : QStringLiteral("当前采样未显示明确的相邻阶段断流或队列丢弃；静态画面/低码率本身不足以归因。");
        return;
    }
    while (hints.size() > 5)
        hints.removeLast();
    diagnosticHint_ = hints.join(QStringLiteral("\n"));
}
