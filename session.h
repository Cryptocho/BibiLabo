#pragma once

#include "api.h"

#include <array>
#include <QObject>
#include <QString>

class Session final : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool online READ online NOTIFY onlineChanged)
    Q_PROPERTY(QString identity READ identity CONSTANT)
    Q_PROPERTY(QString connectionSummary READ connectionSummary NOTIFY connectionStatusChanged)
    Q_PROPERTY(QString relayStatus READ relayStatus NOTIFY connectionStatusChanged)
    Q_PROPERTY(QString peerStatus READ peerStatus NOTIFY connectionStatusChanged)
    Q_PROPERTY(bool mic READ mic NOTIFY micChanged)
    Q_PROPERTY(bool sharing READ sharing NOTIFY sharingChanged)
    Q_PROPERTY(bool systemAudio READ systemAudio NOTIFY systemAudioChanged)
    Q_PROPERTY(bool viewing READ viewing NOTIFY viewingChanged)
    Q_PROPERTY(float level READ level NOTIFY levelChanged)
    Q_PROPERTY(float voiceVolume READ voiceVolume NOTIFY voiceVolumeChanged)
    Q_PROPERTY(float systemVolume READ systemVolume NOTIFY systemVolumeChanged)
    Q_PROPERTY(QString error READ error NOTIFY errorChanged)
    Q_PROPERTY(QImage frame READ frame NOTIFY frameChanged)

public:
    Session(QString host, quint16 port, QString token, QString key, bool sideB,
            QObject *parent = nullptr);

    bool online() const;
    QString identity() const;
    QString connectionSummary() const;
    QString relayStatus() const;
    QString peerStatus() const;
    bool mic() const;
    bool sharing() const;
    bool systemAudio() const;
    bool viewing() const;
    float level() const;
    float voiceVolume() const;
    float systemVolume() const;
    QString error() const;
    QImage frame() const;

    Q_INVOKABLE void setMic(bool enabled);
    Q_INVOKABLE void setSharing(bool enabled);
    Q_INVOKABLE void setSystemAudio(bool enabled);
    Q_INVOKABLE void setVoiceVolume(float volume);
    Q_INVOKABLE void setSystemVolume(float volume);
    Q_INVOKABLE void dismissError();

signals:
    void onlineChanged();
    void connectionStatusChanged();
    void micChanged();
    void sharingChanged();
    void systemAudioChanged();
    void viewingChanged();
    void levelChanged();
    void voiceVolumeChanged();
    void systemVolumeChanged();
    void errorChanged();
    void frameChanged();

private:
    void setOnline(bool online);
    void setLaneState(int lane, Link::State state);
    void setMicState(bool enabled);
    void setSharingState(bool enabled);
    void setSystemAudioState(bool enabled);
    void setViewing(bool viewing);
    void setLevel(float level);
    void setError(QString message);

    Link link_;
    Video video_;
    Audio audio_;
    bool online_ = false;
    bool mic_ = false;
    bool sharing_ = false;
    bool shareHasSentFrame_ = false;
    bool systemAudio_ = false;
    bool viewing_ = false;
    QString identity_;
    std::array<Link::State, 2> laneStates_{Link::State::Connecting,
                                           Link::State::Connecting};
    float level_ = 0.0f;
    float voiceVolume_ = 1.0f;
    float systemVolume_ = 1.0f;
    QString error_;
    QImage frame_;
};
