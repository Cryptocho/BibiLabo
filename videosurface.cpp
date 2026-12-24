#include "videosurface.h"

#include <QPainter>
#include <QVariant>

#include <atomic>

namespace {
struct SurfaceStats {
    std::atomic<quint64> paintedFrames{0};
    std::atomic<int> viewportWidth{0};
    std::atomic<int> viewportHeight{0};
    std::atomic<int> sourceWidth{0};
    std::atomic<int> sourceHeight{0};
    std::atomic<int> displayWidth{0};
    std::atomic<int> displayHeight{0};
    std::atomic<double> scaleFactor{0.0};
};

SurfaceStats &surfaceStats()
{
    static SurfaceStats stats;
    return stats;
}
}

VideoSurface::VideoSurface(QQuickItem *parent)
    : QQuickPaintedItem(parent)
{}

QImage VideoSurface::frame() const
{
    return frame_;
}

void VideoSurface::setFrame(const QImage &frame)
{
    if (frame_.cacheKey() == frame.cacheKey())
        return;
    frame_ = frame;
    update();
    emit frameChanged();
}

void VideoSurface::paint(QPainter *painter)
{
    const QRectF bounds = boundingRect();
    SurfaceStats &stats = surfaceStats();
    stats.viewportWidth.store(qRound(bounds.width()), std::memory_order_relaxed);
    stats.viewportHeight.store(qRound(bounds.height()), std::memory_order_relaxed);
    if (frame_.isNull()) {
        stats.sourceWidth.store(0, std::memory_order_relaxed);
        stats.sourceHeight.store(0, std::memory_order_relaxed);
        stats.displayWidth.store(0, std::memory_order_relaxed);
        stats.displayHeight.store(0, std::memory_order_relaxed);
        stats.scaleFactor.store(0.0, std::memory_order_relaxed);
        return;
    }

    QSizeF fittedSize = frame_.size();
    fittedSize.scale(bounds.size(), Qt::KeepAspectRatio);
    const QRectF target((bounds.width() - fittedSize.width()) / 2.0,
                        (bounds.height() - fittedSize.height()) / 2.0,
                        fittedSize.width(), fittedSize.height());
    stats.sourceWidth.store(frame_.width(), std::memory_order_relaxed);
    stats.sourceHeight.store(frame_.height(), std::memory_order_relaxed);
    stats.displayWidth.store(qRound(target.width()), std::memory_order_relaxed);
    stats.displayHeight.store(qRound(target.height()), std::memory_order_relaxed);
    stats.scaleFactor.store(target.width() / frame_.width(), std::memory_order_relaxed);
    if (target.isEmpty())
        return;

    painter->setRenderHint(QPainter::SmoothPixmapTransform);
    painter->drawImage(target, frame_);
    const qint64 cacheKey = frame_.cacheKey();
    if (!hasPaintedFrame_ || lastPaintedCacheKey_ != cacheKey) {
        stats.paintedFrames.fetch_add(1, std::memory_order_relaxed);
        lastPaintedCacheKey_ = cacheKey;
        hasPaintedFrame_ = true;
    }
}

QVariantMap VideoSurface::takeStats()
{
    SurfaceStats &stats = surfaceStats();
    QVariantMap result;
    result.insert(QStringLiteral("video_painted_frames"),
                  QVariant::fromValue<qulonglong>(
                      stats.paintedFrames.exchange(0, std::memory_order_acq_rel)));
    result.insert(QStringLiteral("video_viewport_width"),
                  stats.viewportWidth.load(std::memory_order_relaxed));
    result.insert(QStringLiteral("video_viewport_height"),
                  stats.viewportHeight.load(std::memory_order_relaxed));
    result.insert(QStringLiteral("video_display_source_width"),
                  stats.sourceWidth.load(std::memory_order_relaxed));
    result.insert(QStringLiteral("video_display_source_height"),
                  stats.sourceHeight.load(std::memory_order_relaxed));
    result.insert(QStringLiteral("video_display_width"),
                  stats.displayWidth.load(std::memory_order_relaxed));
    result.insert(QStringLiteral("video_display_height"),
                  stats.displayHeight.load(std::memory_order_relaxed));
    result.insert(QStringLiteral("video_scale_factor"),
                  stats.scaleFactor.load(std::memory_order_relaxed));
    return result;
}
