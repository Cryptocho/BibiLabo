#include "api.h"

#ifndef Q_OS_WIN
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusUnixFileDescriptor>
#include <QPointer>
#include <QStringList>
#include <QUuid>
#include <QVariantMap>
#endif
#include <QMetaObject>

#include <gst/app/gstappsrc.h>
#include <gst/app/gstappsink.h>
#include <gst/gst.h>
#include <gst/video/video.h>

#include <atomic>
#include <functional>
#include <utility>

#ifndef Q_OS_WIN
#include <unistd.h>
#endif

namespace {
#ifndef Q_OS_WIN
constexpr auto kPortalService = "org.freedesktop.portal.Desktop";
constexpr auto kPortalPath = "/org/freedesktop/portal/desktop";
constexpr auto kScreenCastInterface = "org.freedesktop.portal.ScreenCast";
constexpr auto kRequestInterface = "org.freedesktop.portal.Request";
constexpr auto kSessionInterface = "org.freedesktop.portal.Session";
#endif
constexpr quint64 kMaxEncodedPacket = 16 * 1024 * 1024;
constexpr quint64 kMaxQueuedEncodedBytes = 32 * 1024 * 1024;
constexpr quint64 kMaxQueuedEncodedBuffers = 4;
}

#ifndef Q_OS_WIN
class PortalRequest final : public QObject {
    Q_OBJECT
public:
    using Callback = std::function<void(uint, const QVariantMap &)>;

    PortalRequest(QDBusConnection bus, QString path, Callback callback, QObject *parent)
        : QObject(parent), m_bus(std::move(bus)), m_path(std::move(path)),
          m_callback(std::move(callback))
    {
    }

    bool watchPath(const QString &path)
    {
        if (m_finished || m_paths.contains(path))
            return true;
        if (path.isEmpty() ||
            !m_bus.connect(kPortalService, path, kRequestInterface, "Response", this,
                           SLOT(onResponse(uint,QVariantMap))))
            return false;
        m_paths.append(path);
        if (m_cancelled)
            closePath(path);
        return true;
    }

    QString path() const { return m_path; }
    bool finished() const { return m_finished; }

    void cancel()
    {
        if (m_finished || m_cancelled || !m_bus.isConnected())
            return;
        m_cancelled = true;
        for (const QString &path : m_paths)
            closePath(path);
    }

public slots:
    void onResponse(uint response, const QVariantMap &results)
    {
        if (m_finished)
            return;
        m_finished = true;
        for (const QString &path : std::as_const(m_paths)) {
            m_bus.disconnect(kPortalService, path, kRequestInterface, "Response", this,
                             SLOT(onResponse(uint,QVariantMap)));
        }
        auto callback = std::move(m_callback);
        if (callback)
            callback(response, results);
        deleteLater();
    }

private:
    void closePath(const QString &path)
    {
        QDBusMessage message = QDBusMessage::createMethodCall(
            kPortalService, path, kRequestInterface, "Close");
        m_bus.asyncCall(message);
    }

    QDBusConnection m_bus;
    QString m_path;
    QStringList m_paths;
    Callback m_callback;
    bool m_finished = false;
    bool m_cancelled = false;
};
#endif

struct Video::Impl {
    struct PipelineContext {
        Impl *impl = nullptr;
        quint64 epoch = 0;
        bool decoder = false;
    };

    explicit Impl(Video *video) : owner(video)
#ifndef Q_OS_WIN
        , bus(QDBusConnection::sessionBus())
#endif
    {}

    Video *owner;
#ifndef Q_OS_WIN
    QDBusConnection bus;
#endif
    bool wanted = false;
    bool captureActive = false;
    bool sendingNotified = false;
#ifndef Q_OS_WIN
    QString sessionPath;
    QPointer<PortalRequest> activeRequest;
    QDBusUnixFileDescriptor remoteFd;
#endif
    std::atomic<quint64> captureEpoch{0};
    std::atomic<quint64> decoderEpoch{0};
    std::atomic_bool packetQueued{false};
    std::atomic_bool frameQueued{false};

    GstElement *capturePipeline = nullptr;
    GstElement *decoderPipeline = nullptr;
    GstElement *decoderSource = nullptr;
    PipelineContext *captureContext = nullptr;
    PipelineContext *decoderContext = nullptr;

    bool isCurrentCapture(quint64 epoch) const
    {
        return wanted && captureEpoch.load(std::memory_order_acquire) == epoch;
    }

#ifndef Q_OS_WIN
    static QVariant unwrapped(QVariant value)
    {
        while (value.metaType().id() == qMetaTypeId<QDBusVariant>())
            value = value.value<QDBusVariant>().variant();
        return value;
    }

    static QString objectPath(const QVariantMap &map, const QString &key)
    {
        const QVariant value = unwrapped(map.value(key));
        if (value.metaType().id() == qMetaTypeId<QDBusObjectPath>())
            return value.value<QDBusObjectPath>().path();
        return value.toString();
    }

    static bool firstStreamNode(const QVariantMap &map, quint32 *node)
    {
        const QVariant value = unwrapped(map.value(QStringLiteral("streams")));
        if (value.metaType().id() != qMetaTypeId<QDBusArgument>())
            return false;

        const QDBusArgument streams = value.value<QDBusArgument>();
        if (streams.currentType() != QDBusArgument::ArrayType)
            return false;

        streams.beginArray();
        bool found = false;
        while (!streams.atEnd()) {
            quint32 currentNode = 0;
            QVariantMap properties;
            streams.beginStructure();
            streams >> currentNode >> properties;
            streams.endStructure();
            if (!found) {
                *node = currentNode;
                found = true;
            }
        }
        streams.endArray();
        return found;
    }

    static QString newToken()
    {
        return QStringLiteral("bibilabo_%1")
            .arg(QUuid::createUuid().toString(QUuid::WithoutBraces).remove(QLatin1Char('-')));
    }

    QString requestObjectPath(const QString &handleToken) const
    {
        QString sender = bus.baseService();
        if (!sender.startsWith(QLatin1Char(':')))
            return {};
        sender.remove(0, 1);
        sender.replace(QLatin1Char('.'), QLatin1Char('_'));
        return QStringLiteral("%1/request/%2/%3")
            .arg(QString::fromLatin1(kPortalPath), sender, handleToken);
    }

    void closeRequest(const QString &path)
    {
        if (path.isEmpty() || !bus.isConnected())
            return;
        QDBusMessage message = QDBusMessage::createMethodCall(
            kPortalService, path, kRequestInterface, "Close");
        bus.asyncCall(message);
    }

    void closeSession(const QString &path)
    {
        if (path.isEmpty() || !bus.isConnected())
            return;
        QDBusMessage message = QDBusMessage::createMethodCall(
            kPortalService, path, kSessionInterface, "Close");
        bus.asyncCall(message);
    }

    void request(const QString &method, const QVariantList &arguments,
                 const QString &handleToken, quint64 epoch,
                 PortalRequest::Callback callback)
    {
        // Portals derive this request path from the caller and token, so subscribe before the call.
        const QString predictedPath = requestObjectPath(handleToken);
        if (predictedPath.isEmpty()) {
            failCapture(epoch, QStringLiteral("Could not determine the screen-capture portal request path."), true);
            return;
        }

        auto *portalRequest = new PortalRequest(
            bus, predictedPath,
            [this, method, predictedPath, epoch, callback = std::move(callback)](
                uint response, const QVariantMap &results) mutable {
                if (activeRequest && activeRequest->path() == predictedPath)
                    activeRequest = nullptr;
                if (!isCurrentCapture(epoch)) {
                    if (method == QStringLiteral("CreateSession") && response == 0) {
                        const QString staleSession = objectPath(results, QStringLiteral("session_handle"));
                        closeSession(staleSession);
                    }
                    return;
                }
                if (response != 0) {
                    if (response == 1) {
                        failCapture(epoch, {}, false);
                    } else {
                        failCapture(epoch,
                                    QStringLiteral("Screen-capture permission request failed (portal response %1).")
                                        .arg(response),
                                    true);
                    }
                    return;
                }
                callback(response, results);
            },
            owner);
        activeRequest = portalRequest;
        if (!portalRequest->watchPath(predictedPath)) {
            activeRequest = nullptr;
            portalRequest->deleteLater();
            failCapture(epoch, QStringLiteral("Could not listen for the screen-capture portal response."), true);
            return;
        }

        QDBusMessage message = QDBusMessage::createMethodCall(
            kPortalService, kPortalPath, kScreenCastInterface, method);
        message.setArguments(arguments);
        auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(message), owner);
        const QPointer<PortalRequest> requestGuard(portalRequest);
        QObject::connect(watcher, &QDBusPendingCallWatcher::finished, owner,
                         [this, watcher, method, predictedPath, requestGuard, epoch] {
            QDBusPendingReply<QDBusObjectPath> reply = *watcher;
            watcher->deleteLater();
            if (reply.isError()) {
                if (isCurrentCapture(epoch) && requestGuard && !requestGuard->finished())
                    failCapture(epoch, QStringLiteral("Screen-capture portal %1 failed: %2")
                                           .arg(method, reply.error().message()), true);
                return;
            }

            const QString requestPath = reply.value().path();
            if (!isCurrentCapture(epoch)) {
                if (requestGuard && !requestGuard->finished()) {
                    requestGuard->cancel();
                    if (!requestPath.isEmpty() && !requestGuard->watchPath(requestPath))
                        closeRequest(requestPath);
                }
                return;
            }
            if (requestGuard && !requestGuard->finished() &&
                (requestPath == QStringLiteral("/") || requestPath.isEmpty() ||
                 !requestGuard->watchPath(requestPath))) {
                if (requestGuard)
                    requestGuard->cancel();
                closeRequest(requestPath);
                if (activeRequest && activeRequest->path() == predictedPath)
                    activeRequest = nullptr;
                failCapture(epoch,
                            QStringLiteral("Could not listen for the screen-capture portal's returned request path."),
                            true);
            }
        });
    }
#endif

    void beginCapture()
    {
#ifdef Q_OS_WIN
        startEncoder(captureEpoch.load(std::memory_order_acquire), 0);
#else
        if (!bus.isConnected()) {
            failCapture(captureEpoch.load(),
                        QStringLiteral("The desktop session D-Bus is unavailable; screen sharing cannot start."),
                        true);
            return;
        }

        const quint64 epoch = captureEpoch.load(std::memory_order_acquire);
        QVariantMap options;
        const QString handleToken = newToken();
        options.insert(QStringLiteral("handle_token"), handleToken);
        options.insert(QStringLiteral("session_handle_token"), newToken());
        request(QStringLiteral("CreateSession"), {options}, handleToken, epoch,
                [this, epoch](uint, const QVariantMap &results) {
            if (!isCurrentCapture(epoch)) {
                closeSession(objectPath(results, QStringLiteral("session_handle")));
                return;
            }
            sessionPath = objectPath(results, QStringLiteral("session_handle"));
            if (sessionPath.isEmpty()) {
                failCapture(epoch, QStringLiteral("The screen-capture portal returned no session handle."), true);
                return;
            }
            selectSources(epoch);
        });
#endif
    }

#ifndef Q_OS_WIN
    void selectSources(quint64 epoch)
    {
        QVariantMap options;
        const QString handleToken = newToken();
        options.insert(QStringLiteral("handle_token"), handleToken);
        options.insert(QStringLiteral("types"), uint(1)); // monitor
        options.insert(QStringLiteral("multiple"), false);
        options.insert(QStringLiteral("cursor_mode"), uint(2)); // embedded cursor
        request(QStringLiteral("SelectSources"),
                {QVariant::fromValue(QDBusObjectPath(sessionPath)), options}, handleToken, epoch,
                [this, epoch](uint, const QVariantMap &) { startPortal(epoch); });
    }

    void startPortal(quint64 epoch)
    {
        QVariantMap options;
        const QString handleToken = newToken();
        options.insert(QStringLiteral("handle_token"), handleToken);
        request(QStringLiteral("Start"),
                {QVariant::fromValue(QDBusObjectPath(sessionPath)), QString(), options},
                handleToken, epoch,
                [this, epoch](uint, const QVariantMap &results) {
            quint32 node = 0;
            if (!firstStreamNode(results, &node)) {
                failCapture(epoch, QStringLiteral("The screen-capture portal returned no PipeWire stream."), true);
                return;
            }
            openPipeWire(epoch, node);
        });
    }

    void openPipeWire(quint64 epoch, quint32 node)
    {
        QVariantMap options;
        options.insert(QStringLiteral("handle_token"), newToken());
        QDBusMessage message = QDBusMessage::createMethodCall(
            kPortalService, kPortalPath, kScreenCastInterface, "OpenPipeWireRemote");
        message.setArguments({QVariant::fromValue(QDBusObjectPath(sessionPath)), options});
        auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(message), owner);
        QObject::connect(watcher, &QDBusPendingCallWatcher::finished, owner,
                         [this, watcher, epoch, node] {
            QDBusPendingReply<QDBusUnixFileDescriptor> reply = *watcher;
            watcher->deleteLater();
            if (reply.isError()) {
                if (isCurrentCapture(epoch))
                    failCapture(epoch, QStringLiteral("Could not open the PipeWire screencast: %1")
                                           .arg(reply.error().message()), true);
                return;
            }
            if (!isCurrentCapture(epoch))
                return;
            remoteFd = reply.value();
            if (!remoteFd.isValid()) {
                failCapture(epoch, QStringLiteral("The screen-capture portal returned an invalid PipeWire descriptor."), true);
                return;
            }
            startEncoder(epoch, node);
        });
    }
#endif

    static GstFlowReturn encodedSample(GstAppSink *sink, gpointer data)
    {
        auto *context = static_cast<PipelineContext *>(data);
        Impl *impl = context->impl;
        if (impl->captureEpoch.load(std::memory_order_acquire) != context->epoch)
            return GST_FLOW_OK;

        GstSample *sample = gst_app_sink_pull_sample(sink);
        if (!sample)
            return GST_FLOW_EOS;
        GstBuffer *buffer = gst_sample_get_buffer(sample);
        GstMapInfo mapped{};
        const bool bufferMapped = buffer && gst_buffer_map(buffer, &mapped, GST_MAP_READ);
        if (!bufferMapped || mapped.size == 0 || mapped.size > kMaxEncodedPacket) {
            if (bufferMapped)
                gst_buffer_unmap(buffer, &mapped);
            gst_sample_unref(sample);
            return GST_FLOW_OK;
        }

        if (!impl->packetQueued.exchange(true, std::memory_order_acq_rel)) {
            QByteArray packet(reinterpret_cast<const char *>(mapped.data),
                              static_cast<qsizetype>(mapped.size));
            const quint64 epoch = context->epoch;
            Video *video = impl->owner;
            QMetaObject::invokeMethod(video,
                                      [video, epoch, packet = std::move(packet)]() mutable {
                auto *state = video->d;
                state->packetQueued.store(false, std::memory_order_release);
                if (state->captureEpoch.load(std::memory_order_acquire) == epoch && state->captureActive) {
                    if (!state->sendingNotified) {
                        state->sendingNotified = true;
                        emit video->sending(true);
                    }
                    if (state->captureEpoch.load(std::memory_order_acquire) == epoch && state->captureActive)
                        emit video->packet(std::move(packet));
                }
            }, Qt::QueuedConnection);
        }

        gst_buffer_unmap(buffer, &mapped);
        gst_sample_unref(sample);
        return GST_FLOW_OK;
    }

    static GstFlowReturn decodedSample(GstAppSink *sink, gpointer data)
    {
        auto *context = static_cast<PipelineContext *>(data);
        Impl *impl = context->impl;
        if (impl->decoderEpoch.load(std::memory_order_acquire) != context->epoch)
            return GST_FLOW_OK;

        GstSample *sample = gst_app_sink_pull_sample(sink);
        if (!sample)
            return GST_FLOW_EOS;
        GstCaps *caps = gst_sample_get_caps(sample);
        GstBuffer *buffer = gst_sample_get_buffer(sample);
        GstVideoInfo info;
        gst_video_info_init(&info);
        GstVideoFrame mappedFrame;
        bool mapped = false;
        QImage image;
        if (caps && buffer && gst_video_info_from_caps(&info, caps) &&
            GST_VIDEO_INFO_FORMAT(&info) == GST_VIDEO_FORMAT_RGBA) {
            const guint width = GST_VIDEO_INFO_WIDTH(&info);
            const guint height = GST_VIDEO_INFO_HEIGHT(&info);
            if (width > 0 && height > 0 && width <= 16384 && height <= 16384 &&
                gst_video_frame_map(&mappedFrame, &info, buffer, GST_MAP_READ)) {
                mapped = true;
                const auto *pixels = static_cast<const uchar *>(GST_VIDEO_FRAME_PLANE_DATA(&mappedFrame, 0));
                const gint stride = GST_VIDEO_FRAME_PLANE_STRIDE(&mappedFrame, 0);
                if (pixels && stride >= static_cast<gint>(width * 4)) {
                    const QImage view(pixels, static_cast<int>(width), static_cast<int>(height), stride,
                                      QImage::Format_RGBA8888);
                    if (width > 2560 || height > 1440)
                        image = view.scaled(2560, 1440, Qt::KeepAspectRatio, Qt::FastTransformation);
                    else
                        image = view.copy();
                }
            }
        }
        if (mapped)
            gst_video_frame_unmap(&mappedFrame);
        gst_sample_unref(sample);

        if (!image.isNull() && !impl->frameQueued.exchange(true, std::memory_order_acq_rel)) {
            const quint64 epoch = context->epoch;
            Video *video = impl->owner;
            QMetaObject::invokeMethod(video,
                                      [video, epoch, image = std::move(image)]() mutable {
                auto *state = video->d;
                state->frameQueued.store(false, std::memory_order_release);
                if (state->decoderEpoch.load(std::memory_order_acquire) == epoch)
                    emit video->frame(std::move(image));
            }, Qt::QueuedConnection);
        }
        return GST_FLOW_OK;
    }

    static void decoderPadAdded(GstElement *, GstPad *pad, gpointer data)
    {
        auto *context = static_cast<PipelineContext *>(data);
        Impl *impl = context->impl;
        if (impl->decoderEpoch.load(std::memory_order_acquire) != context->epoch)
            return;
        GstCaps *caps = gst_pad_get_current_caps(pad);
        if (!caps)
            caps = gst_pad_query_caps(pad, nullptr);
        const bool videoPad = caps && !gst_caps_is_empty(caps) && !gst_caps_is_any(caps) &&
                              gst_structure_has_name(gst_caps_get_structure(caps, 0), "video/x-raw");
        if (caps)
            gst_caps_unref(caps);
        if (!videoPad)
            return;

        GstElement *converter = gst_bin_get_by_name(GST_BIN(impl->decoderPipeline), "display-convert");
        if (!converter)
            return;
        GstPad *sinkPad = gst_element_get_static_pad(converter, "sink");
        if (sinkPad && !gst_pad_is_linked(sinkPad)) {
            const GstPadLinkReturn result = gst_pad_link(pad, sinkPad);
            if (result != GST_PAD_LINK_OK)
                impl->postError(true, context->epoch,
                                QStringLiteral("Could not connect the H.264 decoder to the display pipeline."));
        }
        if (sinkPad)
            gst_object_unref(sinkPad);
        gst_object_unref(converter);
    }

    static GstBusSyncReply busMessage(GstBus *, GstMessage *message, gpointer data)
    {
        if (GST_MESSAGE_TYPE(message) != GST_MESSAGE_ERROR && GST_MESSAGE_TYPE(message) != GST_MESSAGE_EOS)
            return GST_BUS_PASS;
        auto *context = static_cast<PipelineContext *>(data);
        if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS) {
            context->impl->postError(context->decoder, context->epoch,
                                     context->decoder
                                         ? QStringLiteral("The H.264 playback stream ended.")
                                         : QStringLiteral("The screen-capture stream ended."));
            return GST_BUS_PASS;
        }
        GError *error = nullptr;
        gchar *debug = nullptr;
        gst_message_parse_error(message, &error, &debug);
        QString text = error ? QString::fromUtf8(error->message)
                             : QStringLiteral("Unknown GStreamer error.");
        if (debug && *debug)
            text += QStringLiteral(" (%1)").arg(QString::fromUtf8(debug));
        if (error)
            g_error_free(error);
        g_free(debug);
        context->impl->postError(context->decoder, context->epoch, text);
        return GST_BUS_PASS;
    }

    void postError(bool decoder, quint64 epoch, QString text)
    {
        Video *video = owner;
        QMetaObject::invokeMethod(video, [video, decoder, epoch, text = std::move(text)] {
            if (decoder)
                video->d->decoderFailed(epoch, text);
            else
                video->d->failCapture(epoch, text, true);
        }, Qt::QueuedConnection);
    }

    static void installBus(GstElement *pipeline, PipelineContext *context)
    {
        GstBus *gstBus = gst_element_get_bus(pipeline);
        if (!gstBus)
            return;
        gst_bus_set_sync_handler(gstBus, &Impl::busMessage, context, nullptr);
        gst_object_unref(gstBus);
    }

    static void stopPipeline(GstElement *&pipeline)
    {
        if (!pipeline)
            return;
        gst_element_set_state(pipeline, GST_STATE_NULL);
        GstBus *gstBus = gst_element_get_bus(pipeline);
        if (gstBus) {
            gst_bus_set_sync_handler(gstBus, nullptr, nullptr, nullptr);
            gst_object_unref(gstBus);
        }
        gst_object_unref(pipeline);
        pipeline = nullptr;
    }

    void startEncoder(quint64 epoch, quint32 node)
    {
        QString source;
#ifndef Q_OS_WIN
        const int pipewireFd = ::dup(remoteFd.fileDescriptor());
        if (pipewireFd < 0) {
            failCapture(epoch, QStringLiteral("Could not duplicate the PipeWire screencast descriptor."), true);
            return;
        }

        source = QStringLiteral(
            "pipewiresrc fd=%1 path=%2 do-timestamp=true max-buffers=3 on-disconnect=error")
            .arg(pipewireFd)
            .arg(node);
#else
        Q_UNUSED(node);
        source = QStringLiteral(
            "d3d11screencapturesrc monitor-index=-1 show-cursor=true ! "
            "video/x-raw,format=BGRA");
#endif
        const QString description = source + QStringLiteral(
            " ! queue max-size-buffers=3 max-size-bytes=0 max-size-time=0 leaky=downstream ! "
            "videorate drop-only=true max-rate=30 ! videoconvert n-threads=2 ! "
            "video/x-raw,format=Y444 ! "
            "x264enc tune=zerolatency speed-preset=veryfast pass=qual quantizer=16 "
            "key-int-max=60 bframes=0 byte-stream=true ! "
            "h264parse config-interval=-1 ! "
            "video/x-h264,stream-format=byte-stream,alignment=au,profile=high-4:4:4 ! "
            "appsink name=encoded sync=false max-buffers=1 drop=true");
        GError *error = nullptr;
        GstElement *pipeline = gst_parse_launch(description.toUtf8().constData(), &error);
        if (!pipeline || error) {
            QString reason = error ? QString::fromUtf8(error->message)
                                   : QStringLiteral("GStreamer did not create the capture pipeline.");
            if (error)
                g_error_free(error);
            if (pipeline)
                gst_object_unref(pipeline);
#ifndef Q_OS_WIN
            ::close(pipewireFd);
#endif
            failCapture(epoch, QStringLiteral("Could not build the screen-capture pipeline: %1").arg(reason), true);
            return;
        }

        GstElement *sinkElement = gst_bin_get_by_name(GST_BIN(pipeline), "encoded");
        if (!sinkElement || !GST_IS_APP_SINK(sinkElement)) {
            if (sinkElement)
                gst_object_unref(sinkElement);
            gst_object_unref(pipeline);
#ifndef Q_OS_WIN
            ::close(pipewireFd);
#endif
            failCapture(epoch, QStringLiteral("The screen-capture pipeline has no H.264 output sink."), true);
            return;
        }

        auto *context = new PipelineContext{this, epoch, false};
        GstAppSinkCallbacks callbacks{};
        callbacks.new_sample = &Impl::encodedSample;
        gst_app_sink_set_callbacks(GST_APP_SINK(sinkElement), &callbacks, context, nullptr);
        installBus(pipeline, context);
        const GstStateChangeReturn started = gst_element_set_state(pipeline, GST_STATE_PLAYING);
        gst_object_unref(sinkElement);
        if (started == GST_STATE_CHANGE_FAILURE) {
            stopPipeline(pipeline);
            delete context;
            failCapture(epoch, QStringLiteral("GStreamer could not start the screen-capture pipeline."), true);
            return;
        }

        capturePipeline = pipeline;
        captureContext = context;
        captureActive = true;
        sendingNotified = false;
    }

    void stopCapturePipeline()
    {
        stopPipeline(capturePipeline);
        delete captureContext;
        captureContext = nullptr;
        captureActive = false;
        sendingNotified = false;
#ifndef Q_OS_WIN
        remoteFd = QDBusUnixFileDescriptor();
#endif
    }

    void stopDecoderPipeline()
    {
        stopPipeline(decoderPipeline);
        decoderSource = nullptr;
        delete decoderContext;
        decoderContext = nullptr;
    }

    void decoderFailed(quint64 epoch, const QString &message)
    {
        if (decoderEpoch.load(std::memory_order_acquire) != epoch || !decoderPipeline)
            return;
        decoderEpoch.fetch_add(1, std::memory_order_acq_rel);
        stopDecoderPipeline();
        emit owner->error(message);
    }

    void failCapture(quint64 epoch, const QString &message, bool reportError)
    {
        if (captureEpoch.load(std::memory_order_acquire) != epoch || !wanted)
            return;
        const bool notifyStopped = wanted || sendingNotified;
        wanted = false;
        captureEpoch.fetch_add(1, std::memory_order_acq_rel);
#ifndef Q_OS_WIN
        if (activeRequest) {
            activeRequest->cancel();
            activeRequest = nullptr;
        }
#endif
        stopCapturePipeline();
#ifndef Q_OS_WIN
        closeSession(sessionPath);
        sessionPath.clear();
#endif
        if (notifyStopped)
            emit owner->sending(false);
        if (reportError && !message.isEmpty())
            emit owner->error(message);
    }

    void stopSharing()
    {
        const bool notifyStopped = wanted || sendingNotified;
        wanted = false;
        captureEpoch.fetch_add(1, std::memory_order_acq_rel);
#ifndef Q_OS_WIN
        if (activeRequest) {
            activeRequest->cancel();
            activeRequest = nullptr;
        }
#endif
        stopCapturePipeline();
#ifndef Q_OS_WIN
        closeSession(sessionPath);
        sessionPath.clear();
#endif
        if (notifyStopped)
            emit owner->sending(false);
    }

    void ensureDecoder()
    {
        if (decoderPipeline)
            return;

        GstElement *pipeline = gst_pipeline_new("bibilabo-video-decoder");
        GstElement *source = gst_element_factory_make("appsrc", "encoded-source");
        GstElement *parser = gst_element_factory_make("h264parse", "h264-parser");
        GstElement *decoder = gst_element_factory_make("decodebin", "h264-decoder");
        GstElement *converter = gst_element_factory_make("videoconvert", "display-convert");
        GstElement *sink = gst_element_factory_make("appsink", "decoded-frames");
        if (!pipeline || !source || !parser || !decoder || !converter || !sink) {
            if (source)
                gst_object_unref(source);
            if (parser)
                gst_object_unref(parser);
            if (decoder)
                gst_object_unref(decoder);
            if (converter)
                gst_object_unref(converter);
            if (sink)
                gst_object_unref(sink);
            if (pipeline)
                gst_object_unref(pipeline);
            emit owner->error(QStringLiteral("Required GStreamer H.264 playback elements are unavailable."));
            return;
        }

        gst_bin_add_many(GST_BIN(pipeline), source, parser, decoder, converter, sink, nullptr);
        if (!gst_element_link_many(source, parser, decoder, nullptr) || !gst_element_link(converter, sink)) {
            gst_object_unref(pipeline);
            emit owner->error(QStringLiteral("Could not link the H.264 playback pipeline."));
            return;
        }

        GstCaps *inputCaps = gst_caps_new_simple("video/x-h264",
                                                 "stream-format", G_TYPE_STRING, "byte-stream",
                                                 "alignment", G_TYPE_STRING, "au", nullptr);
        gst_app_src_set_caps(GST_APP_SRC(source), inputCaps);
        gst_caps_unref(inputCaps);
        gst_app_src_set_stream_type(GST_APP_SRC(source), GST_APP_STREAM_TYPE_STREAM);
        g_object_set(source, "is-live", TRUE, "format", GST_FORMAT_TIME, "do-timestamp", TRUE,
                     "block", FALSE, "max-bytes", kMaxQueuedEncodedBytes,
                     "max-buffers", kMaxQueuedEncodedBuffers, "leaky-type",
                     GST_APP_LEAKY_TYPE_DOWNSTREAM, nullptr);
        g_object_set(parser, "config-interval", -1, nullptr);
        GstCaps *outputCaps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "RGBA", nullptr);
        g_object_set(sink, "caps", outputCaps, "sync", FALSE, "max-buffers", 1, "drop", TRUE,
                     "wait-on-eos", FALSE, nullptr);
        gst_caps_unref(outputCaps);

        const quint64 epoch = decoderEpoch.load(std::memory_order_acquire);
        auto *context = new PipelineContext{this, epoch, true};
        GstAppSinkCallbacks callbacks{};
        callbacks.new_sample = &Impl::decodedSample;
        gst_app_sink_set_callbacks(GST_APP_SINK(sink), &callbacks, context, nullptr);
        g_signal_connect(decoder, "pad-added", G_CALLBACK(&Impl::decoderPadAdded), context);
        installBus(pipeline, context);

        if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
            stopPipeline(pipeline);
            delete context;
            emit owner->error(QStringLiteral("GStreamer could not start the H.264 playback pipeline."));
            return;
        }
        decoderPipeline = pipeline;
        decoderSource = source;
        decoderContext = context;
    }

    void receive(QByteArray packet)
    {
        if (packet.isEmpty()) {
            decoderEpoch.fetch_add(1, std::memory_order_acq_rel);
            stopDecoderPipeline();
            return;
        }
        if (static_cast<quint64>(packet.size()) > kMaxEncodedPacket) {
            decoderEpoch.fetch_add(1, std::memory_order_acq_rel);
            stopDecoderPipeline();
            emit owner->error(QStringLiteral("The received H.264 access unit exceeds the 16 MiB playback limit."));
            return;
        }

        ensureDecoder();
        if (!decoderPipeline || !decoderSource)
            return;
        const guint64 queuedBytes = gst_app_src_get_current_level_bytes(GST_APP_SRC(decoderSource));
        const guint64 queuedBuffers = gst_app_src_get_current_level_buffers(GST_APP_SRC(decoderSource));
        if (queuedBytes + static_cast<guint64>(packet.size()) > kMaxQueuedEncodedBytes ||
            queuedBuffers >= kMaxQueuedEncodedBuffers)
            return;

        GstBuffer *buffer = gst_buffer_new_allocate(nullptr, static_cast<gsize>(packet.size()), nullptr);
        if (!buffer) {
            emit owner->error(QStringLiteral("Could not allocate an H.264 playback buffer."));
            return;
        }
        gst_buffer_fill(buffer, 0, packet.constData(), static_cast<gsize>(packet.size()));
        const GstFlowReturn flow = gst_app_src_push_buffer(GST_APP_SRC(decoderSource), buffer);
        if (flow != GST_FLOW_OK && flow != GST_FLOW_FLUSHING) {
            decoderEpoch.fetch_add(1, std::memory_order_acq_rel);
            stopDecoderPipeline();
            emit owner->error(QStringLiteral("The H.264 playback pipeline rejected an access unit."));
        }
    }

    void shutdown()
    {
        stopSharing();
        decoderEpoch.fetch_add(1, std::memory_order_acq_rel);
        stopDecoderPipeline();
    }
};

Video::Video(QObject *parent) : QObject(parent), d(new Impl(this)) {}

Video::~Video()
{
    d->shutdown();
    delete d;
}

void Video::share(bool enabled)
{
    if (!enabled) {
        d->stopSharing();
        return;
    }
    if (d->wanted)
        return;
    d->wanted = true;
    d->captureEpoch.fetch_add(1, std::memory_order_acq_rel);
    d->beginCapture();
}

void Video::receive(QByteArray packet)
{
    d->receive(std::move(packet));
}

#include "video.moc"
