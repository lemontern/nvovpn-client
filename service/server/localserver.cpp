#include "localserver.h"

#include <QCoreApplication>
#include <QDebug>
#include <QFileInfo>
#include <QLocalServer>
#include <QLocalSocket>
#include <QObject>
#include <QSharedPointer>
#include <QString>

#include "ipc.h"
#include "ipcpeer.h"
#include "ipcsessionwatch.h"
#include "killswitch.h"
#include "logger.h"
#include "router.h"
#include "xray.h"

#ifdef Q_OS_WIN
    #include "tapcontroller_win.h"
#endif

namespace {
Logger logger("WgDaemonServer");
}

LocalServer::LocalServer(QObject *parent) : QObject(parent),
    m_ipcServer(this)
{
    // Create the server and listen outside of QtRO
    m_server = QSharedPointer<QLocalServer>(new QLocalServer(this));
    m_server->setSocketOptions(QLocalServer::WorldAccessOption);

    if (!m_server->listen(amnezia::getIpcServiceUrl())) {
        qDebug() << QString("Unable to start the server: %1.").arg(m_server->errorString());
        return;
    }

    QObject::connect(m_server.data(), &QLocalServer::newConnection, this, [this]() {
        qDebug() << "LocalServer new connection";
        QLocalSocket *socket = m_server->nextPendingConnection();
        // 01.10.2026 (аудит D-12): командовать службой может только наш NvoVPN.exe (см. ipc/ipcpeer.h).
        if (!amnezia::ipcPeerIsTrusted(socket)) {
            socket->abort();
            socket->deleteLater();
            return;
        }
        amnezia::IpcSessionWatch::instance().clientConnected(socket, amnezia::ipcPeerProcessId(socket));
        m_serverNode.addHostSideConnection(socket);

        if (!m_isRemotingEnabled) {
            m_isRemotingEnabled = true;
            m_serverNode.enableRemoting(&m_ipcServer);
        }
    });

    // Init Mozilla Wireguard Daemon
    if (!server.initialize()) {
        logger.error() << "Failed to initialize the server";
        return;
    }

    m_networkWatcher.initialize();
    connect(&m_networkWatcher, &NetworkWatcher::networkChanged, &m_ipcServer, &IpcServer::networkChanged);
    connect(&m_networkWatcher, &NetworkWatcher::wakeup, &m_ipcServer, &IpcServer::wakeup);
    KillSwitch::instance()->init();

#ifdef Q_OS_LINUX
    // Signal handling for a proper shutdown.
    QObject::connect(qApp, &QCoreApplication::aboutToQuit,
                     []() { LinuxDaemon::instance()->deactivate(); });
#endif

#ifdef Q_OS_MAC
    // Signal handling for a proper shutdown.
    QObject::connect(qApp, &QCoreApplication::aboutToQuit,
                     []() { MacOSDaemon::instance()->deactivate(); });
#endif

#ifdef Q_OS_WIN
    // NvoVPN: всё ниже — только для самой службы. Этот же исполняемый файл с параметром «tunneldaemon» работает
    // процессом туннеля AmneziaWG (см. main.cpp) и тоже создаёт этот объект: ему снимать и завершать нечего.
    if (QCoreApplication::arguments().value(1) != QLatin1String("tunneldaemon")) {
        // tun2socks, оставшийся от прежнего запуска службы, держит адаптер и маршруты в нерабочий туннель.
        Utils::killOwnStaleProcesses(Utils::tun2socksPath());

        // Приложение ушло, не отключив VPN, — служба снимает оставленное сама (см. ipc/ipcsessionwatch.h).
        amnezia::IpcSessionWatch::instance().setReleaseHandler(
                [this](const QString &reason) { releaseAbandonedSession(reason); });

        // При остановке служба снимает всё, что в ней поднято, по сигналу aboutToQuit. К этому моменту обработчик
        // остановки уже вернул управление диспетчеру служб: пока он его не вернул, остановить службу туннеля
        // AmneziaWG нельзя (вызов ControlService ждёт 30 секунд и завершается ошибкой). Этот объект при сигнале
        // ещё жив: SystemService::stop() удаляет его тем же сигналом, но позже. Раньше объект удалялся до сигнала,
        // и прежний обработчик обращался к уже удалённому демону.
        QObject::connect(qApp, &QCoreApplication::aboutToQuit, this,
                         [this]() { releaseAbandonedSession(QStringLiteral("the service is stopping")); });
    }
#endif
}

LocalServer::~LocalServer()
{
    // NvoVPN: наблюдатель за соединениями живёт дольше этого объекта — обработчик у него снимаем.
    amnezia::IpcSessionWatch::instance().setReleaseHandler({});
    qDebug() << "Local server stopped";
}

// NvoVPN: снять всё, что осталось в службе от приложения, которое ушло, не отключив VPN, либо при остановке
// самой службы. Каждое действие безвредно, если снимать нечего.
void LocalServer::releaseAbandonedSession(const QString &reason)
{
    qInfo().noquote() << "Releasing the VPN session left in the service:" << reason;

    // VLESS: те же действия и в том же порядке, что выполняет приложение при отключении
    // (XrayProtocol::stop и обработчик состояния Disconnected в VpnConnection).
    m_ipcServer.stopNetworkCheck();
    KillSwitch::instance()->disableKillSwitch();
    Router::StartRoutingIpv6();
    Router::restoreResolvers();
    Xray::getInstance().stopXray();
    m_ipcServer.stopAbandonedProcesses();
    Router::flushDns();
    Router::clearSavedRoutes();

#ifdef Q_OS_WIN
    // AmneziaWG: демон снимает туннель, его службу, DNS и маршруты — как и раньше при остановке службы.
    WindowsDaemon::instance()->deactivate();
    // Демон убирает фильтры напрямую; повторный вызов приводит их к настройке «строгого» режима.
    KillSwitch::instance()->disableKillSwitch();
#endif

    qInfo() << "The VPN session left in the service is released";
}

