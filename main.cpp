#include "session.h"
#include "videosurface.h"
#include "ui/ui.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQmlError>
#include <QStringList>
#include <QTimer>
#include <QTextStream>
#include <QtQml>

#include <gst/gst.h>

namespace {
void printHelp()
{
    QTextStream out(stdout);
    out << "Usage: bibilabo [--help|--smoke-test]\n\n"
           "Environment:\n"
           "  BIBILABO_HOST       relay host\n"
           "  BIBILABO_PORT       relay port (1-65535)\n"
           "  BIBILABO_SIDE       A or B\n"
           "  BIBILABO_TOKEN      64-hex session token\n"
           "  BIBILABO_KEY        64-hex session key / PSK\n"
           "Windows can read export assignments from A.env or B.env next to the executable.\n"
           "--smoke-test loads QML and checks bundled GStreamer elements without capturing.\n";
}

#ifdef Q_OS_WIN
const QStringList kConnectionKeys{
    QStringLiteral("BIBILABO_HOST"),
    QStringLiteral("BIBILABO_PORT"),
    QStringLiteral("BIBILABO_SIDE"),
    QStringLiteral("BIBILABO_TOKEN"),
    QStringLiteral("BIBILABO_KEY"),
};

bool parseConfigValue(const QString &text, QString *value)
{
    const QString input = text.trimmed();
    if (input.isEmpty() || input.startsWith(QLatin1Char('#'))) {
        *value = {};
        return true;
    }

    const QChar quote = input.front();
    if (quote == QLatin1Char('"') || quote == QLatin1Char('\'')) {
        QString parsed;
        for (qsizetype i = 1; i < input.size(); ++i) {
            const QChar character = input.at(i);
            if (quote == QLatin1Char('"') && character == QLatin1Char('\\')
                && i + 1 < input.size()) {
                const QChar escaped = input.at(i + 1);
                if (escaped == QLatin1Char('"') || escaped == QLatin1Char('\\')) {
                    parsed += escaped;
                    ++i;
                    continue;
                }
                parsed += character;
                continue;
            }
            if (character == quote) {
                const QString trailing = input.mid(i + 1).trimmed();
                if (!trailing.isEmpty() && !trailing.startsWith(QLatin1Char('#')))
                    return false;
                *value = parsed;
                return true;
            }
            parsed += character;
        }
        return false;
    }

    qsizetype comment = -1;
    for (qsizetype i = 0; i < input.size(); ++i) {
        if (input.at(i) == QLatin1Char('#')
            && (i == 0 || input.at(i - 1).isSpace())) {
            comment = i;
            break;
        }
        if (input.at(i) == QLatin1Char('"') || input.at(i) == QLatin1Char('\''))
            return false;
    }
    *value = (comment < 0 ? input : input.first(comment)).trimmed();
    return true;
}

bool loadAdjacentConfig(QString *error)
{
    QString side = qEnvironmentVariable("BIBILABO_SIDE").trimmed().toUpper();
    QStringList candidates;
    if (side == QStringLiteral("A") || side == QStringLiteral("B")) {
        candidates << side + QStringLiteral(".env");
    } else {
        candidates << QStringLiteral("B.env") << QStringLiteral("A.env");
    }

    const QDir applicationDir(QCoreApplication::applicationDirPath());
    QString configName;
    QString configPath;
    for (const QString &candidate : candidates) {
        const QString path = applicationDir.filePath(candidate);
        if (QFileInfo::exists(path)) {
            configName = candidate;
            configPath = path;
            break;
        }
    }
    if (configPath.isEmpty())
        return true;

    QFile file(configPath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        *error = QStringLiteral("Cannot read %1 beside the executable.").arg(configName);
        return false;
    }

    bool sideInFile = false;
    QTextStream input(&file);
    qsizetype lineNumber = 0;
    while (!input.atEnd()) {
        const QString line = input.readLine().trimmed();
        ++lineNumber;
        if (line.isEmpty() || line.startsWith(QLatin1Char('#'))
            || !line.startsWith(QStringLiteral("export "))) {
            continue;
        }

        const QString assignment = line.mid(7).trimmed();
        const qsizetype equals = assignment.indexOf(QLatin1Char('='));
        if (equals < 0)
            continue;
        const QString key = assignment.first(equals).trimmed();
        if (!kConnectionKeys.contains(key))
            continue;
        sideInFile |= key == QStringLiteral("BIBILABO_SIDE");

        QString value;
        if (!parseConfigValue(assignment.mid(equals + 1), &value)) {
            *error = QStringLiteral("Invalid quoting in %1 at line %2.")
                         .arg(configName).arg(lineNumber);
            return false;
        }
        const QByteArray keyBytes = key.toLocal8Bit();
        if (qEnvironmentVariable(keyBytes.constData()).isEmpty())
            qputenv(keyBytes.constData(), value.toUtf8());
    }

    if (qEnvironmentVariable("BIBILABO_SIDE").trimmed().isEmpty()
        && !sideInFile) {
        const QString inferredSide = configName.startsWith(QLatin1Char('A'))
            ? QStringLiteral("A") : QStringLiteral("B");
        qputenv("BIBILABO_SIDE", inferredSide.toLatin1());
    }
    return true;
}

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

#ifdef Q_OS_WIN
    QGuiApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("BibiLabo"));
    QString configError;
    if (!loadAdjacentConfig(&configError)) {
        QTextStream(stderr) << configError << '\n';
        return 2;
    }
    configureBundledGStreamer();
#else
    QGuiApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("BibiLabo"));
#endif
    gst_init(&argc, &argv);
    if (smokeTest && !checkBundledGStreamer())
        return 1;

    const QString host = qEnvironmentVariable("BIBILABO_HOST").trimmed();
    const QString portText = qEnvironmentVariable("BIBILABO_PORT");
    const QString side = qEnvironmentVariable("BIBILABO_SIDE").trimmed().toUpper();
    const QString token = qEnvironmentVariable("BIBILABO_TOKEN").trimmed();
    const QString key = qEnvironmentVariable("BIBILABO_KEY").trimmed();
    bool portOk = false;
    const uint portValue = portText.toUInt(&portOk);
    if (host.isEmpty() || !portOk || portValue == 0 || portValue > 65535
        || (side != QStringLiteral("A") && side != QStringLiteral("B"))
        || !validHexKey(token) || !validHexKey(key)) {
#ifdef Q_OS_WIN
        QTextStream(stderr)
            << "连接配置缺失或无效。请设置 BIBILABO_HOST/PORT/SIDE/TOKEN/KEY，或将匹配的 "
               "A.env/B.env 放在 bibilabo.exe 同目录；文件应包含如下格式的行：\n"
               "  export BIBILABO_HOST='relay.example'\n";
#else
        QTextStream(stderr)
            << "连接配置缺失或无效。请设置 BIBILABO_HOST、BIBILABO_PORT、BIBILABO_SIDE、"
               "BIBILABO_TOKEN 和 BIBILABO_KEY。\n";
#endif
        printHelp();
        return 2;
    }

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
