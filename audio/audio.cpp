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
#include <utility>

namespace {
constexpr auto microphone =
#ifdef Q_OS_WIN
    "wasapi2src buffer-time=80000 latency-time=10000 ! "
#else
    "pulsesrc name=source client-name=BibiLabo buffer-time=80000 latency-time=10000 ! "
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
        "opusenc name=encoder bitrate=192000 frame-size=20 complexity=10 ! "
        "appsink name=out sync=false max-buffers=10 drop=true";
}

struct Meter {
    std::atomic<int> latest{0}, peak{0}, buffers{0};
};

GstPadProbeReturn measure(GstPad *, GstPadProbeInfo *info, gpointer data)
{
    auto &meter = *static_cast<Meter *>(data);
    auto *buffer = GST_PAD_PROBE_INFO_BUFFER(info);
    GstMapInfo map;
    if (gst_buffer_map(buffer, &map, GST_MAP_READ)) {
        int peak = 0;
        for (gsize i = 0; i + 1 < map.size; i += 2)
            peak = std::max(peak, std::abs(int(qint16(GST_READ_UINT16_LE(map.data + i)))));
        meter.latest = peak;
        int previous = meter.peak.load();
        while (previous < peak && !meter.peak.compare_exchange_weak(previous, peak)) {}
        gst_buffer_unmap(buffer, &map);
    }
    ++meter.buffers;
    return GST_PAD_PROBE_OK;
}

void watch(GstElement *element, const char *name, Meter &meter)
{
    auto *pad = gst_element_get_static_pad(element, name);
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, measure, &meter, nullptr);
    gst_object_unref(pad);
}

struct Pipeline {
    GstElement *pipeline = nullptr;
    GstElement *endpoint = nullptr;
#ifndef Q_OS_WIN
    std::unique_ptr<Monitor> monitor;
#endif
    QElapsedTimer lastPacket, lastRenderedAt, retry;
    double gain = 1;
    Meter pcm, output;
    int packets = 0;
    bool failed = false;
    GstElement *sink = nullptr;
    guint64 lastRendered = 0, rendered = 0;

    ~Pipeline() { stop(); }

    void countRendered()
    {
        if (!sink)
            return;
        auto *stats = gst_base_sink_get_stats(GST_BASE_SINK(sink));
        guint64 count = 0;
        if (gst_structure_get_uint64(stats, "rendered", &count) && count != lastRendered) {
            rendered += count >= lastRendered ? count - lastRendered : count;
            if (count)
                lastRenderedAt.start();
            lastRendered = count;
        }
        gst_structure_free(stats);
    }

    void stop()
    {
        if (pipeline) {
            countRendered();
            gst_clear_object(&sink);
            lastRendered = 0;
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

    QString start(const char *description, bool playback, bool desktop = false)
    {
        failed = false;
        lastRenderedAt.invalidate();
        if (!playback)
            lastPacket.invalidate();
        GError *error = nullptr;
        pipeline = gst_parse_launch_full(description, nullptr, GST_PARSE_FLAG_FATAL_ERRORS, &error);
        if (error) {
            QString text = QString::fromUtf8(error->message);
#ifdef Q_OS_WIN
            if (desktop && g_error_matches(error, GST_PARSE_ERROR, GST_PARSE_ERROR_NO_SUCH_PROPERTY))
                text = QStringLiteral("排除本程序的回放需要 Windows 内部版本 20348 或更高及 GStreamer 1.22 或更高");
#endif
            g_error_free(error);
            stop();
            return text;
        }
        endpoint = gst_bin_get_by_name(GST_BIN(pipeline), playback ? "in" : "out");
        if (playback) {
            volume(gain);
            sink = gst_bin_get_by_name(GST_BIN(pipeline), "speaker");
            // opusdec outputs S16LE. Measure before any device format conversion.
            auto *volume = gst_bin_get_by_name(GST_BIN(pipeline), "gain");
            watch(volume, "sink", pcm);
            watch(volume, "src", output);
            gst_object_unref(volume);
        } else {
            auto *encoder = gst_bin_get_by_name(GST_BIN(pipeline), "encoder");
            watch(encoder, "sink", pcm);
            gst_object_unref(encoder);
#ifndef Q_OS_WIN
            if (desktop)
                monitor = std::make_unique<Monitor>(pipeline);
#endif
        }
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
                    if (player == &systemPlayer)
                        player->countRendered();
                    if (auto error = player->poll(); !error.isEmpty()) {
                        player->failed = true;
                        player->retry.start();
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
                pipe.pcm.latest = 0;
                emit owner->level(0);
            }
        } else if (!pipe.pipeline) {
            auto error = voice ? pipe.start(microphone, false) : pipe.start(desktop().constData(), false, true);
            if (!error.isEmpty())
                failed(track, error);
            else
                timer.start();
        }
    }

    void failed(Track track, const QString &message)
    {
        (track == Track::Voice ? mic : system).failed = true;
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
            ++pipe.packets;
            pipe.lastPacket.start();
            emit owner->packet(track, data);
            if (track == Track::Voice)
                emit owner->level(pipe.pcm.latest.load() / 32768.f);
        }
    }
};

Audio::Audio(QObject *parent) : QObject(parent), d(new Impl(this)) {}
Audio::~Audio() { delete d; }
void Audio::mic(bool enabled) { d->capture(Track::Voice, enabled); }
void Audio::systemAudio(bool enabled) { d->capture(Track::System, enabled); }

QVariantMap Audio::takeStats()
{
    QVariantMap stats;
    auto collect = [&](const QString &input, Pipeline &capture, const QString &output, Pipeline &player) {
        stats[input + "Active"] = capture.pipeline != nullptr;
        stats[input + "Error"] = capture.failed;
        stats[input + "Pcm"] = capture.pcm.buffers.exchange(0);
        stats[input + "Peak"] = capture.pcm.peak.exchange(0) / 32768.;
        stats[input + "Out"] = std::exchange(capture.packets, 0);
        stats[output + "In"] = std::exchange(player.packets, 0);
        stats[output + "Decoded"] = player.pcm.buffers.exchange(0);
        stats[output + "Peak"] = player.pcm.peak.exchange(0) / 32768.;
        stats[output + "SinkPeak"] = player.output.peak.exchange(0) / 32768.;
        player.countRendered();
        stats[output + "Sink"] = qulonglong(std::exchange(player.rendered, 0));
        GstState state = GST_STATE_NULL;
        if (player.pipeline)
            gst_element_get_state(player.pipeline, &state, nullptr, 0);
        stats[output + "Playing"] = state == GST_STATE_PLAYING;
        stats[output + "Error"] = player.failed;
    };
    collect("mic", d->mic, "voice", d->voicePlayer);
    collect("system", d->system, "systemAudio", d->systemPlayer);
    stats["systemAudioVolume"] = d->systemPlayer.gain;
    if (d->system.lastPacket.isValid())
        stats["systemOutAgeMs"] = d->system.lastPacket.elapsed();
    if (d->systemPlayer.lastPacket.isValid())
        stats["systemAudioInAgeMs"] = d->systemPlayer.lastPacket.elapsed();
    if (d->systemPlayer.lastRenderedAt.isValid())
        stats["systemAudioSinkAgeMs"] = d->systemPlayer.lastRenderedAt.elapsed();
#ifndef Q_OS_WIN
    if (d->system.monitor)
        d->system.monitor->takeStats(stats);
    if (d->systemPlayer.sink && stats["systemAudioPlaying"].toBool()) {
        gboolean muted = FALSE;
        double volume = 0;
        g_object_get(d->systemPlayer.sink, "mute", &muted, "volume", &volume, nullptr);
        stats["systemAudioStreamMuted"] = bool(muted);
        stats["systemAudioStreamVolume"] = volume;
    }
    if (d->mic.pipeline) {
        auto *source = gst_bin_get_by_name(GST_BIN(d->mic.pipeline), "source");
        gchar *device = nullptr;
        gboolean muted = FALSE;
        g_object_get(source, "current-device", &device, "mute", &muted, nullptr);
        if (device && *device) {
            stats["micDevice"] = QString::fromUtf8(device);
            stats["micMuted"] = bool(muted);
        }
        g_free(device);
        gst_object_unref(source);
    }
#endif
    return stats;
}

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
    ++player.packets;
    player.lastPacket.start();
    if (!player.pipeline) {
        // Back off after device failure rather than reopening it on every packet.
        if (player.retry.isValid() && !player.retry.hasExpired(2000))
            return;
        auto description = QByteArray("appsrc name=in is-live=true format=time do-timestamp=true "
            "max-buffers=10 leaky-type=downstream caps=audio/x-opus,rate=48000,channel-mapping-family=0,channels=")
            + (voice ? "1" : "2") + " ! opusdec ! volume name=gain ! audioconvert ! "
#ifdef Q_OS_WIN
            "audioresample ! wasapi2sink "
#else
            "pulsesink client-name=BibiLabo stream-properties=\"props,application.id=org.bibilabo.playback\" "
#endif
            "name=speaker sync=false buffer-time=120000 latency-time=10000";
        if (auto error = player.start(description.constData(), true); !error.isEmpty()) {
            player.failed = true;
            player.retry.start();
            emit this->error(QStringLiteral("音频播放：") + error);
            return;
        }
        d->timer.start();
    }
    auto *buffer = gst_buffer_new_allocate(nullptr, data.size(), nullptr);
    gst_buffer_fill(buffer, 0, data.constData(), data.size());
    if (gst_app_src_push_buffer(GST_APP_SRC(player.endpoint), buffer) != GST_FLOW_OK)
        player.failed = true;
}
