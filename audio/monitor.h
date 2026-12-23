#pragma once

#include <gst/gst.h>
#include <pulse/pulseaudio.h>
#include <map>

// Owned by the system capture pipeline; all Pulse callbacks run in poll().
class Monitor {
public:
    explicit Monitor(GstElement *pipeline);
    ~Monitor();
    Monitor(const Monitor &) = delete;
    Monitor &operator=(const Monitor &) = delete;
    bool poll();

private:
    static void ready(pa_context *, void *);
    static void changed(pa_context *, pa_subscription_event_type_t, uint32_t, void *);
    static void found(pa_context *, const pa_sink_input_info *, int, void *);
    void remove(uint32_t index);
    struct Input {
        pa_stream *stream;
        GstElement *source;
    };
    std::map<uint32_t, Input> inputs;
    GstElement *pipeline;
    GstElement *mixer;
    pa_mainloop *loop = pa_mainloop_new();
    pa_context *context = nullptr;
    bool failed = false;
};
