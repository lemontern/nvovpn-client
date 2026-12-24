#include "localserver.h"

#include <QCoreApplication>
#include <QDebug>
#include <QFileInfo>
#include <QLocalServer>
#include <QLocalSocket>
#include <QObject>
#include <QSharedPointer>
#include <QString>
#include <QTimer>

#include "channelretry.h"
#include "ipc.h"
#include "ipcpeer.h"
#include "ipcpipeguard.h"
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

    // NvoVPN: каналы открываются с повтором. Раньше при неудаче конструктор выходил сразу: служба оставалась
    // запущенной, но глухой — приложение получало ошибку службы до её перезапуска, — и вдобавок без всего, что
    // настраивается ниже (наблюдение за сетью, защита от утечек, уборка за прежним запуском, снятие оставленного
    // сеанса). Теперь остальное настраивается в любом случае, а канал служба откроет, как только сможет.
    listenForClients();

    // Init Mozilla Wireguard Daemon
    openTunnelDaemonChannel();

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
    // процессом туннеля AmneziaWG (см. main.cpp). С версии 1.0.6.9 тот процесс этого объекта не создаёт: он
    // завершается, как только туннель остановлен. Проверка оставлена на случай, если объект снова там окажется.
    if (QCoreApplication::arguments().value(1) != QLatin1String("tunneldaemon")) {
        // tun2socks, оставшийся от прежнего запуска службы, держит адаптер и маршруты в нерабочий туннель.
        Utils::killOwnStaleProcesses(Utils::tun2socksPath());

        // Приложение ушло, не отключив VPN, — служба снимает оставленное сама (см. ipc/ipcsessionwatch.h).
        amnezia::IpcSessionWatch::instance().setReleaseHandler(
                [this](const QString &reason) { releaseAbandonedSession(reason); });

        // Снятие при остановке службы делает SystemService::executeApplication() — после выхода из цикла событий.
        // Прежний обработчик сигнала aboutToQuit убран: объект с демоном к тому моменту был уже удалён.
    }
#endif
}

// NvoVPN: открыть канал, по которому приложение командует службой; при неудаче — повтор по таймеру.
void LocalServer::listenForClients()
{
    // NvoVPN: первый экземпляр канала служба создаёт сама — он задаёт права канала: посторонняя программа не
    // сможет добавить к нему свои экземпляры и принимать подключения приложения (см. ipc/ipcpipeguard.h). Свой
    // экземпляр закрывается при выходе отсюда, когда QLocalServer уже создал свои.
    amnezia::IpcPipeGuard guard;
    QString reason;
    bool listening = false;
    if (guard.reserve(amnezia::getIpcServiceUrl(), &reason)) {
        listening = m_server->listen(amnezia::getIpcServiceUrl());
        if (!listening) {
            reason = m_server->errorString();
        }
    }

    if (listening) {
        if (m_clientChannelFailures > 0) {
            qInfo().noquote() << QString("The application channel is open after %1 failed attempt(s)").arg(m_clientChannelFailures);
        }
        m_clientChannelFailures = 0;
        return;
    }

    ++m_clientChannelFailures;
    const int delayMs = channelRetryDelayMs(m_clientChannelFailures);
    qCritical().noquote() << QString("Unable to open the application channel: %1. The application cannot reach the service; "
                                     "failed attempts in a row: %2, the next attempt in %3 s")
                                     .arg(reason)
                                     .arg(m_clientChannelFailures)
                                     .arg(delayMs / 1000);
    QTimer::singleShot(delayMs, this, &LocalServer::listenForClients);
}

// NvoVPN: открыть канал демона туннеля AmneziaWG; при неудаче — повтор по таймеру.
void LocalServer::openTunnelDaemonChannel()
{
    if (server.initialize()) {
        if (m_daemonChannelFailures > 0) {
            qInfo().noquote() << QString("The tunnel daemon channel is open after %1 failed attempt(s)").arg(m_daemonChannelFailures);
        }
        m_daemonChannelFailures = 0;
        return;
    }

    ++m_daemonChannelFailures;
    const int delayMs = channelRetryDelayMs(m_daemonChannelFailures);
    qCritical().noquote() << QString("Unable to open the tunnel daemon channel. AmneziaWG cannot be started; "
                                     "failed attempts in a row: %1, the next attempt in %2 s")
                                     .arg(m_daemonChannelFailures)
                                     .arg(delayMs / 1000);
    QTimer::singleShot(delayMs, this, &LocalServer::openTunnelDaemonChannel);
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
    const bool coreStopped = Xray::getInstance().stopXray();
    m_ipcServer.stopAbandonedProcesses();
    Router::flushDns();
    Router::clearSavedRoutes();

#ifdef Q_OS_WIN
    // AmneziaWG: демон снимает туннель, его службу, DNS и маршруты — как и раньше при остановке службы.
    WindowsDaemon::instance()->deactivate();
    // Демон убирает фильтры напрямую; повторный вызов приводит их к настройке «строгого» режима.
    KillSwitch::instance()->disableKillSwitch();
#endif

    if (coreStopped) {
        qInfo() << "The VPN session left in the service is released";
    } else {
        qWarning() << "The VPN session left in the service is released, but the xray core reported an error while stopping";
    }
}

