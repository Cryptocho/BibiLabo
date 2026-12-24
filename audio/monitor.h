#pragma once

#include <gst/gst.h>
#include <pulse/pulseaudio.h>
#include <QElapsedTimer>
#include <QVariantMap>
#include <map>
#include <optional>

// Owned by the system capture pipeline; all Pulse callbacks run in poll().
class Monitor {
public:
    explicit Monitor(GstElement *pipeline);
    ~Monitor();
    Monitor(const Monitor &) = delete;
    Monitor &operator=(const Monitor &) = delete;
    bool poll();
    void takeStats(QVariantMap &stats);

private:
    static void ready(pa_context *, void *);
    static void changed(pa_context *, pa_subscription_event_type_t, uint32_t, void *);
    static void found(pa_context *, const pa_sink_input_info *, int, void *);
    static void forward(pa_stream *, size_t, void *);
    void queryMute(uint32_t index);
    void remove(uint32_t index);
    struct Input {
        Monitor &monitor;
        pa_stream *stream;
        GstElement *source;
        std::optional<bool> muted;
    };
    std::map<uint32_t, Input> inputs;
    QElapsedTimer lastPcm;
    int buffers = 0, peak = 0;
    GstElement *pipeline;
    GstElement *mixer;
    pa_mainloop *loop = pa_mainloop_new();
    pa_context *context = nullptr;
    bool failed = false;
};
