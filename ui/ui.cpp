#include "ui.h"

#include <QtGlobal>

#ifndef Q_OS_WIN
#include <LayerShellQt/Window>
#else
#include <QGuiApplication>
#include <QScreen>
#endif
#include <QPainterPath>
#include <QQmlApplicationEngine>
#include <QQuickItem>
#include <QQuickWindow>

#ifndef Q_OS_WIN
using Layer = LayerShellQt::Window;

static void overlay(QWindow *window, Layer::Anchors anchors, QMargins margins, QString scope)
{
    // Attach only to these surfaces, leaving the viewer on xdg-shell.
    auto *layer = Layer::get(window);
    layer->setScope(scope);
    layer->setLayer(Layer::LayerOverlay);
    layer->setAnchors(anchors);
    layer->setMargins(margins);
    layer->setExclusiveZone(0);
    layer->setKeyboardInteractivity(Layer::KeyboardInteractivityNone);
}
#endif

void launchUi(QQmlApplicationEngine &engine)
{
    engine.load(QUrl(QStringLiteral("qrc:/ui/Capsule.qml")));
    auto *shell = qobject_cast<QQuickWindow *>(engine.rootObjects().value(0));
    if (!shell)
        return;

    auto *pip = shell->findChild<QQuickWindow *>("pip");
    auto *panel = shell->findChild<QQuickItem *>("panel");
#ifndef Q_OS_WIN
    overlay(shell, Layer::AnchorTop, {0, 6, 0, 0}, QStringLiteral("bibilabo"));
    overlay(pip, {Layer::AnchorBottom, Layer::AnchorRight}, {0, 0, 16, 16}, QStringLiteral("bibilabo-pip"));
#else
    if (QScreen *screen = shell->screen() ? shell->screen() : QGuiApplication::primaryScreen()) {
        const QRect area = screen->availableGeometry();
        shell->setPosition(area.x() + (area.width() - shell->width()) / 2, area.y() + 6);
        if (pip)
            pip->setPosition(area.x() + area.width() - pip->width() - 16,
                             area.y() + area.height() - pip->height() - 16);
    }
#endif

    // Restrict input to the rounded capsule, including while it animates.
    auto updateMask = [shell, panel, previous = QRectF()]() mutable {
        const QRectF rect(panel->position(), panel->size());
        if (previous == rect)
            return;
        previous = rect;
        QPainterPath path;
        const qreal radius = panel->property("radius").toReal();
        path.addRoundedRect(rect, radius, radius);
        shell->setMask(QRegion(path.toFillPolygon().toPolygon()));
    };
    updateMask();
    QObject::connect(shell, &QQuickWindow::afterAnimating, shell, updateMask);
    shell->show();
}
