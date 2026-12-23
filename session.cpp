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
}

Session::Session(QString host, quint16 port, QString token, QString key, bool sideB,
                 QObject *parent)
    : QObject(parent), link_(this), video_(this), audio_(this)
{
    connect(&link_, &Link::online, this, &Session::setOnline);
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
