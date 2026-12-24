#include "session.h"

#include <QtGlobal>

#include <utility>

namespace {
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
