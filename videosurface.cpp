#include "videosurface.h"

#include <QPainter>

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
    if (frame_.isNull())
        return;

    const QRectF bounds = boundingRect();
    QSizeF fittedSize = frame_.size();
    fittedSize.scale(bounds.size(), Qt::KeepAspectRatio);
    const QRectF target((bounds.width() - fittedSize.width()) / 2.0,
                        (bounds.height() - fittedSize.height()) / 2.0,
                        fittedSize.width(), fittedSize.height());
    painter->setRenderHint(QPainter::SmoothPixmapTransform);
    painter->drawImage(target, frame_);
}
