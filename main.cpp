#include "session.h"
#include "videosurface.h"
#include "ui/ui.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQmlError>
#include <QStandardPaths>
#include <QSettings>
#include <QTimer>
#include <QTextStream>
#include <QtQml>

#include <gst/gst.h>

namespace {
void printHelp()
{
    QTextStream(stdout) << "Usage: bibilabo [--help|--smoke-test]\n"
        "Linux: ~/.config/bibilabo/config.env (respects XDG_CONFIG_HOME)\n"
        "Windows: config.env next to bibilabo.exe\n"
        "One KEY=value per line: BIBILABO_HOST, BIBILABO_PORT, BIBILABO_SIDE (A or B),\n"
        "BIBILABO_TOKEN and BIBILABO_KEY (64 hex digits each).\n";
}

#ifdef Q_OS_WIN
void configureBundledGStreamer()
{
    const QDir applicationDir(QCoreApplication::applicationDirPath());
    const QString pluginDir = applicationDir.filePath(QStringLiteral("lib/gstreamer-1.0"));
    if (!QDir(pluginDir).exists())
        return;

    const QByteArray nativePluginDir = QDir::toNativeSeparators(pluginDir).toLocal8Bit();
    qputenv("GST_PLUGIN_PATH_1_0", nativePluginDir);
    qputenv("GST_PLUGIN_SYSTEM_PATH_1_0", nativePluginDir);
    qunsetenv("GST_PLUGIN_PATH");
    qunsetenv("GST_PLUGIN_SYSTEM_PATH");

    const QString scannerPath = applicationDir.filePath(QStringLiteral("gst-plugin-scanner.exe"));
    if (QFileInfo::exists(scannerPath))
        qputenv("GST_PLUGIN_SCANNER", QDir::toNativeSeparators(scannerPath).toLocal8Bit());
}
#endif

bool checkBundledGStreamer()
{
#ifdef Q_OS_WIN
    static constexpr const char *requiredElements[] = {
        "appsrc", "appsink", "queue", "decodebin", "audioconvert", "audioresample", "volume",
        "opusenc", "opusdec", "videorate", "videoconvert", "x264enc",
        "h264parse", "avdec_h264", "wasapi2src", "wasapi2sink",
        "d3d11screencapturesrc",
    };
    for (const char *name : requiredElements) {
        GstElementFactory *factory = gst_element_factory_find(name);
        if (!factory) {
            QTextStream(stderr) << "Missing bundled GStreamer element: " << name << '\n';
            return false;
        }
        if (QString::fromLatin1(name) == QStringLiteral("wasapi2src")) {
            GstElement *source = gst_element_factory_create(factory, nullptr);
            auto *objectClass = source ? G_OBJECT_GET_CLASS(source) : nullptr;
            const bool hasLoopbackMode = objectClass
                && g_object_class_find_property(objectClass, "loopback-mode");
            const bool hasTargetPid = objectClass
                && g_object_class_find_property(objectClass, "loopback-target-pid");
            if (source)
                gst_object_unref(source);
            if (!hasLoopbackMode || !hasTargetPid) {
                QTextStream(stderr)
                    << "Bundled wasapi2src lacks loopback-mode or loopback-target-pid.\n";
                gst_object_unref(factory);
                return false;
            }
        }
        gst_object_unref(factory);
    }
#endif
    return true;
}

bool validHexKey(const QString &value)
{
    if (value.size() != 64)
        return false;
    for (const QChar character : value) {
        const ushort codepoint = character.unicode();
        if (!((codepoint >= '0' && codepoint <= '9')
              || (codepoint >= 'a' && codepoint <= 'f')
              || (codepoint >= 'A' && codepoint <= 'F'))) {
            return false;
        }
    }
    return true;
}
}

int main(int argc, char *argv[])
{
    bool smokeTest = false;
    for (int i = 1; i < argc; ++i) {
        const QString arg = QString::fromLocal8Bit(argv[i]);
        if (arg == QStringLiteral("--help") || arg == QStringLiteral("-h")) {
            printHelp();
            return 0;
        }
        if (arg == QStringLiteral("--smoke-test") && !smokeTest) {
            smokeTest = true;
            continue;
        }
        QTextStream(stderr) << "Unknown argument: " << arg << '\n';
        printHelp();
        return 2;
    }

    QGuiApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("BibiLabo"));
#ifdef Q_OS_WIN
    const QString path = QCoreApplication::applicationDirPath() + "/config.env";
#else
    const QString path = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)
                         + "/bibilabo/config.env";
#endif
    QSettings config(path, QSettings::IniFormat);
    const QString host = config.value("BIBILABO_HOST").toString().trimmed();
    const uint portValue = config.value("BIBILABO_PORT").toUInt();
    const QString side = config.value("BIBILABO_SIDE").toString().trimmed().toUpper();
    const QString token = config.value("BIBILABO_TOKEN").toString().trimmed();
    const QString key = config.value("BIBILABO_KEY").toString().trimmed();
    if (config.status() != QSettings::NoError || host.isEmpty() || !portValue || portValue > 65535
        || (side != "A" && side != "B") || !validHexKey(token) || !validHexKey(key)) {
        QTextStream(stderr) << "连接配置缺失或无效：" << path << "\n";
        printHelp();
        return 2;
    }

#ifdef Q_OS_WIN
    configureBundledGStreamer();
#endif
    gst_init(&argc, &argv);
    if (smokeTest && !checkBundledGStreamer())
        return 1;

    qmlRegisterType<VideoSurface>("BibiLabo", 1, 0, "VideoSurface");

    Session session(host, static_cast<quint16>(portValue),
                    token, key,
                    side == QStringLiteral("B"));
    QQmlApplicationEngine engine;
    if (smokeTest) {
        QObject::connect(&engine, &QQmlEngine::warnings, &engine,
                         [](const QList<QQmlError> &warnings) {
            for (const QQmlError &warning : warnings)
                QTextStream(stderr) << warning.toString() << '\n';
        });
    }
    engine.rootContext()->setContextProperty(QStringLiteral("session"), &session);
#ifdef Q_OS_WIN
    engine.addImportPath(
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("qml")));
#endif
    launchUi(engine);
    if (engine.rootObjects().isEmpty()) {
        if (smokeTest) {
            QTextStream(stderr) << "QML smoke test failed to create the root window.\n";
            for (const QString &path : engine.importPathList())
                QTextStream(stderr) << "QML import path: " << path << '\n';
        }
        return 1;
    }
    if (smokeTest) {
        QTimer::singleShot(750, [&app] { app.quit(); });
    }
    return app.exec();
}
