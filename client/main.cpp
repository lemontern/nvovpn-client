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
bool isAnotherInstanceRunning()
{
    // NvoVPN: имя — своё, то же, что слушает AmneziaApplication::startLocalServer(). Прежнее совпадало с именем
    // оригинального AmneziaVPN: пока его окно запущено (хотя бы свёрнуто), NvoVPN принимал его за свою вторую
    // копию и через секунду выходил, а на экран поднималось чужое окно.
    QLocalSocket socket;
    socket.connectToServer("NvoVPNInstance");
    if (socket.waitForConnected(500)) {
        qWarning() << "NvoVPN is already running";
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
    if (isAnotherInstanceRunning()) {
        QTimer::singleShot(1000, &app, [&]() { app.quit(); });
        return app.exec();
    }
    app.startLocalServer();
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
