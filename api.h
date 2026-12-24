#pragma once

#include <QObject>
#include <QByteArray>
#include <QImage>
#include <QString>
#include <QVariantMap>

enum class Track : quint8 { Control, Video, Voice, System };

class Link final : public QObject {
    Q_OBJECT
public:
    enum class State : quint8 {
        Connecting,
        RelayUnavailable,
        AwaitingAdmission,
        WaitingPeer,
        TlsHandshake,
        Connected,
        Denied,
        Busy,
        NoAcknowledgement,
        Unsupported,
        RelayDisconnected,
        TlsFailed
    };
    Q_ENUM(State)

    explicit Link(QObject *parent = nullptr);
    ~Link() override;

    void start(QString host, quint16 port, QString token, QString key, bool sideB);
    void send(Track track, QByteArray packet);
    QVariantMap takeStats();

signals:
    void error(QString message);
    void online(bool online);
    void laneState(int lane, State state);
    void received(Track track, QByteArray packet);

private:
    struct Impl;
    Impl *d;
};

class Video final : public QObject {
    Q_OBJECT
public:
    explicit Video(QObject *parent = nullptr);
    ~Video() override;

    void share(bool enabled);
    void receive(QByteArray packet);
    QVariantMap takeStats();

signals:
    void error(QString message);
    void sending(bool sending);
    void packet(QByteArray packet);
    void frame(QImage image);

private:
    struct Impl;
    Impl *d;
};

class Audio final : public QObject {
    Q_OBJECT
public:
    explicit Audio(QObject *parent = nullptr);
    ~Audio() override;

    void mic(bool enabled);
    void systemAudio(bool enabled);
    void volume(float voice, float system);
    void receive(Track track, QByteArray packet);
    QVariantMap takeStats();

signals:
    void error(QString message);
    void packet(Track track, QByteArray packet);
    void level(float level);

private:
    struct Impl;
    Impl *d;
};
