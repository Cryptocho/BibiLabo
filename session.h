#pragma once

#include "api.h"

#include <array>
#include <QElapsedTimer>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantMap>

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
    Q_PROPERTY(QVariantMap localStats READ localStats NOTIFY statsChanged)
    Q_PROPERTY(QVariantMap peerStats READ peerStats NOTIFY statsChanged)
    Q_PROPERTY(QVariantMap relayStats READ relayStats NOTIFY statsChanged)
    Q_PROPERTY(QString diagnosticHint READ diagnosticHint NOTIFY statsChanged)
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
    QVariantMap localStats() const;
    QVariantMap peerStats() const;
    QVariantMap relayStats() const;
    QString diagnosticHint() const;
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
    void statsChanged();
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
    void sampleStats();
    void handleControl(QByteArray packet);
    void clearRemoteStats();
    void updateDiagnosticHint();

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
    QVariantMap localStats_;
    QVariantMap peerStats_;
    QVariantMap relayStats_;
    QString diagnosticHint_;
    QTimer statsTimer_;
    QElapsedTimer statsClock_;
    qint64 lastStatsSampleAtMs_ = -1;
    qint64 peerStatsReceivedAtMs_ = -1;
    qint64 peerRttUpdatedAtMs_ = -1;
    quint32 pendingPingNonce_ = 0;
    std::array<quint32, 4> recentPingNonces_{};
    std::array<qint64, 4> recentPingTimes_{{-1, -1, -1, -1}};
    double peerRttMs_ = -1.0;
    QString error_;
    QImage frame_;
};
