#include "monitor.h"

#include <gst/app/gstappsrc.h>
#include <QCoreApplication>
#include <algorithm>
#include <utility>

namespace {
bool excluded(pa_proplist *props)
{
    auto property = [props](const char *key) {
        return QByteArray(pa_proplist_gets(props, key));
    };
    return property(PA_PROP_APPLICATION_ID) == "org.bibilabo.playback"
        || property(PA_PROP_APPLICATION_NAME) == "BibiLabo"
        || property(PA_PROP_APPLICATION_PROCESS_ID) == QByteArray::number(QCoreApplication::applicationPid());
}
}

void Monitor::forward(pa_stream *stream, size_t, void *data)
{
    auto &input = *static_cast<Input *>(data);
    const void *pcm;
    size_t size;
    if (pa_stream_peek(stream, &pcm, &size) < 0 || !size)
        return;
    if (pcm) {
        auto &monitor = input.monitor;
        monitor.lastPcm.start();
        ++monitor.buffers;
        auto *bytes = static_cast<const guint8 *>(pcm);
        for (size_t i = 0; i + 1 < size; i += 2)
            monitor.peak = std::max(monitor.peak, std::abs(int(qint16(GST_READ_UINT16_LE(bytes + i)))));
        auto *buffer = gst_buffer_new_allocate(nullptr, size, nullptr);
        gst_buffer_fill(buffer, 0, pcm, size);
        if (gst_app_src_push_buffer(GST_APP_SRC(input.source), buffer) != GST_FLOW_OK)
            monitor.failed = true;
    }
    pa_stream_drop(stream);
}

void Monitor::takeStats(QVariantMap &stats)
{
    int ready = 0, known = 0, muted = 0;
    for (const auto &[index, input] : inputs) {
        if (pa_stream_get_state(input.stream) != PA_STREAM_READY)
            continue;
        ++ready;
        known += input.muted.has_value();
        muted += input.muted.value_or(false);
    }
    stats["systemMonitors"] = ready;
    if (known == ready)
        stats["systemMonitorsMuted"] = muted;
    stats["systemMonitorPcm"] = std::exchange(buffers, 0);
    stats["systemMonitorPeak"] = std::exchange(peak, 0) / 32768.;
    if (lastPcm.isValid())
        stats["systemMonitorAgeMs"] = lastPcm.elapsed();
}

Monitor::Monitor(GstElement *pipeline)
    : pipeline(pipeline), mixer(gst_bin_get_by_name(GST_BIN(pipeline), "mix"))
{
    if (loop)
        context = pa_context_new(pa_mainloop_get_api(loop), "BibiLabo");
    if (context) {
        pa_context_set_state_callback(context, ready, this);
        failed = pa_context_connect(context, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0;
    }
}

Monitor::~Monitor()
{
    while (!inputs.empty())
        remove(inputs.begin()->first);
    if (context) {
        pa_context_set_state_callback(context, nullptr, nullptr);
        pa_context_disconnect(context);
        pa_context_unref(context);
    }
    if (loop)
        pa_mainloop_free(loop);
    gst_object_unref(mixer);
}

bool Monitor::poll()
{
    return context && pa_mainloop_iterate(loop, 0, nullptr) >= 0 && !failed;
}

void Monitor::ready(pa_context *context, void *data)
{
    auto &self = *static_cast<Monitor *>(data);
    const auto state = pa_context_get_state(context);
    if (state == PA_CONTEXT_READY) {
        pa_context_set_subscribe_callback(context, changed, data);
        const auto mask = pa_subscription_mask_t(PA_SUBSCRIPTION_MASK_SINK_INPUT | PA_SUBSCRIPTION_MASK_SOURCE_OUTPUT);
        auto *sub = pa_context_subscribe(context, mask,
            [](pa_context *, int ok, void *data) {
                if (!ok)
                    static_cast<Monitor *>(data)->failed = true;
            }, data);
        auto *list = pa_context_get_sink_input_info_list(context, found, data);
        self.failed = !sub || !list;
        if (sub)
            pa_operation_unref(sub);
        if (list)
            pa_operation_unref(list);
    } else if (!PA_CONTEXT_IS_GOOD(state)) {
        self.failed = true;
    }
}

void Monitor::queryMute(uint32_t index)
{
    // Resolve by stream index again on reply: short-lived streams can be gone.
    auto *op = pa_context_get_source_output_info(context, index,
        [](pa_context *, const pa_source_output_info *info, int, void *data) {
            if (!info)
                return;
            for (auto &[id, input] : static_cast<Monitor *>(data)->inputs) {
                if (pa_stream_get_index(input.stream) == info->index) {
                    input.muted = info->mute || (info->has_volume && pa_cvolume_is_muted(&info->volume));
                    break;
                }
            }
        }, this);
    if (op)
        pa_operation_unref(op);
}

void Monitor::changed(pa_context *context, pa_subscription_event_type_t event, uint32_t index, void *data)
{
    auto &self = *static_cast<Monitor *>(data);
    if ((event & PA_SUBSCRIPTION_EVENT_FACILITY_MASK) == PA_SUBSCRIPTION_EVENT_SOURCE_OUTPUT) {
        if ((event & PA_SUBSCRIPTION_EVENT_TYPE_MASK) == PA_SUBSCRIPTION_EVENT_CHANGE) {
            for (const auto &[id, input] : self.inputs) {
                if (pa_stream_get_index(input.stream) == index)
                    self.queryMute(index);
            }
        }
        return;
    }
    if ((event & PA_SUBSCRIPTION_EVENT_TYPE_MASK) == PA_SUBSCRIPTION_EVENT_REMOVE) {
        self.remove(index);
    } else if ((event & PA_SUBSCRIPTION_EVENT_TYPE_MASK) == PA_SUBSCRIPTION_EVENT_NEW) {
        if (auto *op = pa_context_get_sink_input_info(context, index, found, data))
            pa_operation_unref(op);
        else
            self.failed = true;
    }
}

void Monitor::found(pa_context *context, const pa_sink_input_info *info, int end, void *data)
{
    auto &self = *static_cast<Monitor *>(data);
    if (end < 0 && pa_context_errno(context) != PA_ERR_NOENTITY)
        self.failed = true;
    if (!info || self.inputs.contains(info->index) || excluded(info->proplist))
        return;

    // A whole-sink monitor would include incoming calls. Pin each recorder to
    // one playback stream and never let WirePlumber fall back to a microphone.
    const pa_sample_spec format{PA_SAMPLE_S16LE, 48000, 2};
    auto *props = pa_proplist_new();
    pa_proplist_sets(props, "node.dont-fallback", "true");
    auto *stream = pa_stream_new_with_proplist(context, "BibiLabo", &format, nullptr, props);
    pa_proplist_free(props);
    const auto frame = uint32_t(pa_usec_to_bytes(20000, &format));
    const pa_buffer_attr attr{UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, frame};
    if (!stream || pa_stream_set_monitor_stream(stream, info->index) < 0
        || pa_stream_connect_record(stream, "@DEFAULT_MONITOR@", &attr, PA_STREAM_DONT_MOVE) < 0) {
        if (stream)
            pa_stream_unref(stream);
        self.failed = true;
        return;
    }

    pa_stream_set_state_callback(stream, [](pa_stream *stream, void *data) {
        if (pa_stream_get_state(stream) == PA_STREAM_READY)
            static_cast<Monitor *>(data)->queryMute(pa_stream_get_index(stream));
        if (pa_stream_get_state(stream) != PA_STREAM_FAILED)
            return;
        // Short-lived sounds can disappear before the monitor connects.
        const int error = pa_context_errno(pa_stream_get_context(stream));
        if (error != PA_ERR_NOENTITY && error != PA_ERR_KILLED)
            static_cast<Monitor *>(data)->failed = true;
    }, data);
    auto *src = gst_element_factory_make("appsrc", nullptr);
    auto *caps = gst_caps_from_string("audio/x-raw,format=S16LE,layout=interleaved,rate=48000,channels=2");
    g_object_set(src, "caps", caps, "is-live", TRUE, "format", GST_FORMAT_TIME, "do-timestamp", TRUE,
                 "max-bytes", guint64(frame) * 10, "leaky-type", GST_APP_LEAKY_TYPE_DOWNSTREAM, nullptr);
    gst_caps_unref(caps);
    gst_bin_add(GST_BIN(self.pipeline), src);
    auto input = self.inputs.emplace(info->index, Input{self, stream, src, {}}).first;
    if (!gst_element_link(src, self.mixer) || !gst_element_sync_state_with_parent(src)) {
        self.failed = true;
        return;
    }
    pa_stream_set_read_callback(stream, forward, &input->second);
}

void Monitor::remove(uint32_t index)
{
    auto node = inputs.extract(index);
    if (node.empty())
        return;
    const auto &[monitor, stream, source, muted] = node.mapped();
    pa_stream_set_state_callback(stream, nullptr, nullptr);
    pa_stream_set_read_callback(stream, nullptr, nullptr);
    pa_stream_disconnect(stream);
    pa_stream_unref(stream);
    gst_element_set_state(source, GST_STATE_NULL);
    auto *src = gst_element_get_static_pad(source, "src");
    if (auto *pad = gst_pad_get_peer(src)) {
        gst_pad_unlink(src, pad);
        gst_element_release_request_pad(mixer, pad);
        gst_object_unref(pad);
    }
    gst_object_unref(src);
    gst_bin_remove(GST_BIN(pipeline), source);
}
