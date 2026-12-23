#include "ui.h"

#include <LayerShellQt/Window>
#include <QPainterPath>
#include <QQmlApplicationEngine>
#include <QQuickItem>
#include <QQuickWindow>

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

void launchUi(QQmlApplicationEngine &engine)
{
    engine.load(QUrl(QStringLiteral("qrc:/ui/Capsule.qml")));
    auto *shell = qobject_cast<QQuickWindow *>(engine.rootObjects().value(0));
    if (!shell)
        return;

    auto *pip = shell->findChild<QQuickWindow *>("pip");
    auto *panel = shell->findChild<QQuickItem *>("panel");
    overlay(shell, Layer::AnchorTop, {0, 6, 0, 0}, QStringLiteral("bibilabo"));
    overlay(pip, {Layer::AnchorBottom, Layer::AnchorRight}, {0, 0, 16, 16}, QStringLiteral("bibilabo-pip"));

    // Keep the layer surface stable. On Wayland the mask is the input region;
    // even during expansion clicks outside the rounded panel pass through.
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
