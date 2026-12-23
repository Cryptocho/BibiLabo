#include "session.h"
#include "videosurface.h"
#include "ui/ui.h"

#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QStringList>
#include <QTextStream>
#include <QtQml>

#include <gst/gst.h>

namespace {
void printHelp()
{
    QTextStream out(stdout);
    out << "Usage: bibilabo [--help]\n\n"
           "Environment:\n"
           "  BIBILABO_HOST       relay host\n"
           "  BIBILABO_PORT       relay port (1-65535)\n"
           "  BIBILABO_SIDE       A or B\n"
           "  BIBILABO_TOKEN      64-hex session token\n"
           "  BIBILABO_KEY        64-hex session key / PSK\n";
}
}

int main(int argc, char *argv[])
{
    for (int i = 1; i < argc; ++i) {
        const QString arg = QString::fromLocal8Bit(argv[i]);
        if (arg == QStringLiteral("--help") || arg == QStringLiteral("-h")) {
            printHelp();
            return 0;
        }
        QTextStream(stderr) << "Unknown argument: " << arg << '\n';
        printHelp();
        return 2;
    }

    const QString host = qEnvironmentVariable("BIBILABO_HOST").trimmed();
    const QString portText = qEnvironmentVariable("BIBILABO_PORT");
    const QString side = qEnvironmentVariable("BIBILABO_SIDE").trimmed().toUpper();
    bool portOk = false;
    const uint portValue = portText.toUInt(&portOk);
    if (host.isEmpty() || !portOk || portValue == 0 || portValue > 65535
        || (side != QStringLiteral("A") && side != QStringLiteral("B"))) {
        QTextStream(stderr) << "Set BIBILABO_HOST, BIBILABO_PORT, and BIBILABO_SIDE (A or B).\n";
        printHelp();
        return 2;
    }

    gst_init(&argc, &argv);
    QGuiApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("BibiLabo"));
    qmlRegisterType<VideoSurface>("BibiLabo", 1, 0, "VideoSurface");

    Session session(host, static_cast<quint16>(portValue),
                    qEnvironmentVariable("BIBILABO_TOKEN"),
                    qEnvironmentVariable("BIBILABO_KEY"),
                    side == QStringLiteral("B"));
    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("session"), &session);
    launchUi(engine);
    if (engine.rootObjects().isEmpty())
        return 1;

    return app.exec();
}
