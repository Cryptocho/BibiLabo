#include "api.h"
#ifdef Q_OS_WIN
#include <QCoreApplication>
#else
#include "monitor.h"
#endif

#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <QElapsedTimer>
#include <QTimer>
#include <algorithm>
#include <atomic>
#include <memory>

namespace {
constexpr auto microphone =
#ifdef Q_OS_WIN
    "wasapi2src buffer-time=80000 latency-time=10000 ! "
#else
    "pulsesrc client-name=BibiLabo buffer-time=80000 latency-time=10000 ! "
#endif
    "audioconvert ! audioresample ! audio/x-raw,format=S16LE,rate=48000,channels=1 ! "
    "opusenc name=encoder audio-type=voice bitrate=96000 frame-size=20 complexity=10 ! "
    "appsink name=out sync=false max-buffers=10 drop=true";

QByteArray desktop()
{
#ifdef Q_OS_WIN
    // Require process exclusion: plain device loopback would send the peer's audio back.
    return QByteArray("wasapi2src loopback=true loopback-mode=exclude-process-tree loopback-target-pid=")
        + QByteArray::number(QCoreApplication::applicationPid()) + " ! audioconvert ! audioresample ! "
#else
    return "audiomixer name=mix force-live=true ignore-inactive-pads=true latency=60000000 ! "
#endif
        "audio/x-raw,format=S16LE,rate=48000,channels=2 ! "
        "opusenc bitrate=192000 frame-size=20 complexity=10 ! "
        "appsink name=out sync=false max-buffers=10 drop=true";
}

GstPadProbeReturn measure(GstPad *, GstPadProbeInfo *info, gpointer data)
{
    auto *buffer = GST_PAD_PROBE_INFO_BUFFER(info);
    GstMapInfo map;
    if (gst_buffer_map(buffer, &map, GST_MAP_READ)) {
        int peak = 0;
        for (gsize i = 0; i + 1 < map.size; i += 2)
            peak = std::max(peak, std::abs(int(qint16(GST_READ_UINT16_LE(map.data + i)))));
        static_cast<std::atomic<int> *>(data)->store(peak);
        gst_buffer_unmap(buffer, &map);
    }
    return GST_PAD_PROBE_OK;
}

struct Pipeline {
    GstElement *pipeline = nullptr;
    GstElement *endpoint = nullptr;
#ifndef Q_OS_WIN
    std::unique_ptr<Monitor> monitor;
#endif
    QElapsedTimer lastPacket;
    double gain = 1;

    ~Pipeline() { stop(); }

    void stop()
    {
        if (pipeline) {
            gst_element_set_state(pipeline, GST_STATE_NULL);
#ifndef Q_OS_WIN
            monitor.reset();
#endif
            gst_clear_object(&endpoint);
            gst_clear_object(&pipeline);
        }
    }

    void volume(double value)
    {
        gain = std::clamp(value, 0., 1.);
        if (pipeline) {
            auto *element = gst_bin_get_by_name(GST_BIN(pipeline), "gain");
            g_object_set(element, "volume", gain, nullptr);
            gst_object_unref(element);
        }
    }

    QString start(const char *description, bool playback, std::atomic<int> *peak = nullptr)
    {
        GError *error = nullptr;
        pipeline = gst_parse_launch_full(description, nullptr, GST_PARSE_FLAG_FATAL_ERRORS, &error);
        if (error) {
            QString text = QString::fromUtf8(error->message);
#ifdef Q_OS_WIN
            if (!playback && !peak && g_error_matches(error, GST_PARSE_ERROR, GST_PARSE_ERROR_NO_SUCH_PROPERTY))
                text = QStringLiteral("排除本程序的回放需要 Windows 内部版本 20348 或更高及 GStreamer 1.22 或更高");
#endif
            g_error_free(error);
            stop();
            return text;
        }
        endpoint = gst_bin_get_by_name(GST_BIN(pipeline), playback ? "in" : "out");
        if (playback) {
            volume(gain);
        } else if (peak) {
            auto *encoder = gst_bin_get_by_name(GST_BIN(pipeline), "encoder");
            auto *pad = gst_element_get_static_pad(encoder, "sink");
            gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, measure, peak, nullptr);
            gst_object_unref(pad);
            gst_object_unref(encoder);
        }
#ifndef Q_OS_WIN
        else {
            monitor = std::make_unique<Monitor>(pipeline);
        }
#endif
        if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
            auto message = poll();
            stop();
            return message.isEmpty() ? QStringLiteral("无法启动音频设备") : message;
        }
        return {};
    }

    QString poll()
    {
#ifndef Q_OS_WIN
        if (monitor && !monitor->poll())
            return QStringLiteral("无法监视 PipeWire 播放流，请检查 pipewire-pulse");
#endif
        auto *bus = gst_element_get_bus(pipeline);
        auto *message = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR);
        gst_object_unref(bus);
        if (!message)
            return {};
        GError *error = nullptr;
        gst_message_parse_error(message, &error, nullptr);
        QString text = QString::fromUtf8(error->message);
        g_error_free(error);
        gst_message_unref(message);
        return text;
    }
};
}

struct Audio::Impl {
    Audio *owner;
    QTimer timer;
    std::atomic<int> peak{0};
    Pipeline mic, system, voicePlayer, systemPlayer;

    explicit Impl(Audio *owner) : owner(owner)
    {
        timer.setTimerType(Qt::PreciseTimer);
        timer.setInterval(10);
        QObject::connect(&timer, &QTimer::timeout, owner, [this] {
            drain(mic, Track::Voice);
            drain(system, Track::System);
            for (auto *player : {&voicePlayer, &systemPlayer}) {
                if (player->pipeline) {
                    if (auto error = player->poll(); !error.isEmpty()) {
                        player->stop();
                        emit this->owner->error(QStringLiteral("音频播放：") + error);
                    } else if (player->lastPacket.hasExpired(2000)) {
                        player->stop();
                    }
                }
            }
            if (!mic.pipeline && !system.pipeline && !voicePlayer.pipeline && !systemPlayer.pipeline)
                timer.stop();
        });
    }

    void capture(Track track, bool enabled)
    {
        const bool voice = track == Track::Voice;
        auto &pipe = voice ? mic : system;
        if (!enabled) {
            pipe.stop();
            if (voice) {
                peak = 0;
                emit owner->level(0);
            }
        } else if (!pipe.pipeline) {
            auto error = voice ? pipe.start(microphone, false, &peak) : pipe.start(desktop().constData(), false);
            if (!error.isEmpty())
                failed(track, error);
            else
                timer.start();
        }
    }

    void failed(Track track, const QString &message)
    {
        capture(track, false);
        emit owner->error((track == Track::Voice ? QStringLiteral("麦克风：") : QStringLiteral("系统声音：")) + message);
    }

    void drain(Pipeline &pipe, Track track)
    {
        if (!pipe.pipeline)
            return;
        if (auto error = pipe.poll(); !error.isEmpty()) {
            failed(track, error);
            return;
        }
        while (pipe.endpoint) {
            auto *sample = gst_app_sink_try_pull_sample(GST_APP_SINK(pipe.endpoint), 0);
            if (!sample)
                break;
            auto *buffer = gst_sample_get_buffer(sample);
            QByteArray data(gst_buffer_get_size(buffer), Qt::Uninitialized);
            gst_buffer_extract(buffer, 0, data.data(), data.size());
            gst_sample_unref(sample);
            emit owner->packet(track, data);
            if (track == Track::Voice)
                emit owner->level(peak.load() / 32768.f);
        }
    }
};

Audio::Audio(QObject *parent) : QObject(parent), d(new Impl(this)) {}
Audio::~Audio() { delete d; }
void Audio::mic(bool enabled) { d->capture(Track::Voice, enabled); }
void Audio::systemAudio(bool enabled) { d->capture(Track::System, enabled); }

void Audio::volume(float voice, float system)
{
    d->voicePlayer.volume(voice);
    d->systemPlayer.volume(system);
}

void Audio::receive(Track track, QByteArray data)
{
    if ((track != Track::Voice && track != Track::System) || data.isEmpty() || data.size() > 1275)
        return;
    const bool voice = track == Track::Voice;
    auto &player = voice ? d->voicePlayer : d->systemPlayer;
    if (!player.pipeline) {
        // Back off after device failure rather than reopening it on every packet.
        if (player.lastPacket.isValid() && !player.lastPacket.hasExpired(2000))
            return;
        player.lastPacket.start();
        auto description = QByteArray("appsrc name=in is-live=true format=time do-timestamp=true "
            "max-buffers=10 leaky-type=downstream caps=audio/x-opus,rate=48000,channel-mapping-family=0,channels=")
            + (voice ? "1" : "2") + " ! opusdec ! audioconvert ! volume name=gain ! "
#ifdef Q_OS_WIN
            "audioresample ! wasapi2sink "
#else
            "pulsesink client-name=BibiLabo stream-properties=\"props,application.id=org.bibilabo.playback\" "
#endif
            "sync=false buffer-time=120000 latency-time=10000";
        if (auto error = player.start(description.constData(), true); !error.isEmpty()) {
            emit this->error(QStringLiteral("音频播放：") + error);
            return;
        }
        d->timer.start();
    }
    player.lastPacket.start();
    auto *buffer = gst_buffer_new_allocate(nullptr, data.size(), nullptr);
    gst_buffer_fill(buffer, 0, data.constData(), data.size());
    gst_app_src_push_buffer(GST_APP_SRC(player.endpoint), buffer);
}
