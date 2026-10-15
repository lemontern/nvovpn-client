#include <QDebug>
#include <QTimer>
#include <QIcon>
#include <libssh/libssh.h>

#include "amneziaApplication.h"
#include "core/utils/osSignalHandler.h"
#include "core/utils/migrations.h"
#include "version.h"

#ifdef Q_OS_WIN
    #include "Windows.h"
#endif

#if defined(Q_OS_IOS)
    #include "platforms/ios/QtAppDelegate-C-Interface.h"
#endif

#if !defined(Q_OS_ANDROID) && !defined(Q_OS_IOS) && !defined(MACOS_NE)
// 04.09.2026: приложение могли запустить по ссылке nvovpn://login?code=… (кнопка «Открыть приложение» в письме).
// Windows/Linux передают её аргументом командной строки; macOS — событием FileOpen (см. AmneziaApplication::event).
static QString deepLinkFromArgs(int argc, char *argv[])
{
    for (int i = 1; i < argc; ++i) {
        const QString arg = QString::fromLocal8Bit(argv[i]).trimmed();
        if (arg.startsWith(QStringLiteral("nvovpn://"), Qt::CaseInsensitive)) {
            return arg;
        }
    }
    return {};
}

bool isAnotherInstanceRunning(const QString &deepLink)
{
    QLocalSocket socket;
    socket.connectToServer("AmneziaVPNInstance");
    if (socket.waitForConnected(500)) {
        qWarning() << "AmneziaVPN is already running";
        // отдаём ссылку уже работающему экземпляру — он выполнит вход и поднимет окно
        if (!deepLink.isEmpty()) {
            socket.write(deepLink.toUtf8());
            socket.flush();
            socket.waitForBytesWritten(1000);
            socket.disconnectFromServer();
        }
        return true;
    }
    return false;
}
#endif

int main(int argc, char *argv[])
{
    Migrations migrationsManager;
    migrationsManager.doMigrations();

#ifdef Q_OS_WIN
    AllowSetForegroundWindow(ASFW_ANY);
#endif

#ifdef Q_OS_ANDROID
    // QTBUG-95974 QTBUG-95764 QTBUG-102168
    qputenv("QT_ANDROID_DISABLE_ACCESSIBILITY", "1");
    qputenv("ANDROID_OPENSSL_SUFFIX", "_3");
#endif

    AmneziaApplication app(argc, argv);
    OsSignalHandler::setup();

    // NvoVPN: иконка окна/таскбара (не зависит от exe-ресурса и кэша иконок ОС).
    // 07.10.2026: на macOS НЕ ставим — Qt подменяет ею иконку в Доке, а nvoAppIcon.png квадратная во весь холст
    // (как для iOS/Android, где форму режет система), и в Доке выходил «голый квадрат». На Mac Док берёт
    // иконку бандла (images/app.icns — тот же рисунок по шаблону macOS: сквиркл, поля, тень).
#if !defined(Q_OS_MACOS)
    app.setWindowIcon(QIcon(QStringLiteral(":/images/nvoAppIcon.png")));
#endif

    ssh_init();
    QObject::connect(&app, &QCoreApplication::aboutToQuit, []() {
        ssh_finalize();
    });

#if !defined(Q_OS_ANDROID) && !defined(Q_OS_IOS) && !defined(MACOS_NE)
    const QString deepLink = deepLinkFromArgs(argc, argv);
    if (isAnotherInstanceRunning(deepLink)) {
        QTimer::singleShot(1000, &app, [&]() { app.quit(); });
        return app.exec();
    }
    app.startLocalServer();
    if (!deepLink.isEmpty()) {
        app.handleDeepLink(deepLink);   // применится после init(), ядро ещё не поднято
    }
#endif

// Allow to raise app window if secondary instance launched
#ifdef Q_OS_WIN
    AllowSetForegroundWindow(0);
#endif

    app.registerTypes();

    app.setApplicationName(APPLICATION_NAME);
    app.setOrganizationName(ORGANIZATION_NAME);
    app.setApplicationDisplayName(APPLICATION_NAME);

    app.loadFonts();

    bool doExec = app.parseCommands();

    if (doExec) {
        app.init();

        qInfo().noquote() << QString("Started %1 version %2 %3").arg(APPLICATION_NAME, APP_VERSION, GIT_COMMIT_HASH);
        qInfo().noquote() << QString("%1 (%2)").arg(QSysInfo::prettyProductName(), QSysInfo::currentCpuArchitecture());

        return app.exec();
    }
    return 0;
}
