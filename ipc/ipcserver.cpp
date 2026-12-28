#include "ipcserver.h"

#include <QDateTime>
#include <QDebug>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QObject>
#include <QRandomGenerator>
#include <QRemoteObjectHost>
#include <QRemoteObjectNode>
#include <QString>
#include <QStringList>

#include <limits>

#include "logger.h"
#include "ipcpeer.h"
#include "ipcpipeguard.h"
#include "ipcsessionwatch.h"
#include "router.h"
#include "killswitch.h"
#include "xray.h"

#ifdef Q_OS_WIN
    #include "tapcontroller_win.h"
#endif


IpcServer::IpcServer(QObject *parent) : IpcInterfaceSource(parent)
{
    connect(&m_pingHelper, &PingHelper::connectionLose, this, &IpcServer::connectionLose);
}

int IpcServer::createPrivilegedProcess()
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::createPrivilegedProcess";
#endif

    // NvoVPN (D-12): номер канала процесса — случайный. Раньше номера шли подряд (1, 2, 3…), и имя следующего
    // канала было известно заранее: посторонняя программа могла занять его раньше службы, и тогда процесс не
    // создавался вовсе (см. ниже) — подключение по VLESS срывалось, пока она держит имя. Случайное имя заранее
    // не занять. Номер положительный: отрицательные значения — коды отказа (ipc.h).
    int processId = 0;
    for (int attempt = 0; attempt < 32 && processId == 0; ++attempt) {
        const int candidate = QRandomGenerator::system()->bounded(1, std::numeric_limits<int>::max());
        if (!m_processes.contains(candidate)) {
            processId = candidate;
        }
    }
    if (processId == 0) {
        qWarning() << "Unable to pick a free number for the process channel";
        return amnezia::ipcProcessChannelFailed;
    }

    ProcessDescriptor pd(this);

    pd.localServer->setSocketOptions(QLocalServer::WorldAccessOption);

    // NvoVPN: и у канала процесса первый экземпляр создаёт сама служба — он задаёт права канала (см.
    // ipcpipeguard.h). Если имя всё же занято посторонней программой, канал не открывается, и процесс не
    // создаётся. Свой экземпляр закрывается при выходе отсюда.
    amnezia::IpcPipeGuard guard;
    QString guardError;
    if (!guard.reserve(amnezia::getIpcProcessUrl(processId), &guardError)) {
        qWarning().noquote() << QString("Unable to open the process channel %1: %2").arg(processId).arg(guardError);
        // Приложению сообщается, что имя канала занято: это тот же случай, что чужой канал службы, и человеку
        // называется та же причина.
        return guard.nameInUse() ? amnezia::ipcProcessChannelNameTaken : amnezia::ipcProcessChannelFailed;
    }

    if (!pd.localServer->listen(amnezia::getIpcProcessUrl(processId))) {
        qDebug() << QString("Unable to start the server: %1.").arg(pd.localServer->errorString());
        return amnezia::ipcProcessChannelFailed;
    }

    // Make sure any connections are handed to QtRO
    QObject::connect(pd.localServer.data(), &QLocalServer::newConnection, this, [pd]() {
        qDebug() << "IpcServer new connection";
        QLocalSocket *socket = pd.localServer->nextPendingConnection();
        // 01.10.2026 (аудит D-12): каналы привилегированных процессов — тоже только для нашего NvoVPN.exe.
        if (!amnezia::ipcPeerIsTrusted(socket)) {
            socket->abort();
            socket->deleteLater();
            return;
        }
        amnezia::IpcSessionWatch::instance().clientConnected(socket, amnezia::ipcPeerProcessId(socket));
        if (pd.serverNode) {
            pd.serverNode->addHostSideConnection(socket);
            pd.serverNode->enableRemoting(pd.ipcProcess.data());
        }
        // NvoVPN: канал процесса нужен одному подключению — окну, которое этот процесс создало. Приняв его, канал
        // больше не слушаем. Раньше он слушал до перезапуска службы: на каждый запуск tun2socks в системе оставалось
        // имя канала с полусотней слушающих экземпляров, и к нему мог подключиться кто-то ещё. Закрытие отложено до
        // возврата в цикл событий: закрывать сервер прямо из его же сигнала нельзя.
        QLocalServer *listener = pd.localServer.data();
        QMetaObject::invokeMethod(listener, [listener]() { listener->close(); }, Qt::QueuedConnection);
    });

    QObject::connect(pd.serverNode.data(), &QRemoteObjectHost::error, this,
                     [pd](QRemoteObjectNode::ErrorCode errorCode) { qDebug() << "QRemoteObjectHost::error" << errorCode; });

    QObject::connect(pd.serverNode.data(), &QRemoteObjectHost::destroyed, this, [pd]() { qDebug() << "QRemoteObjectHost::destroyed"; });

    m_processes.insert(processId, pd);

    return processId;
}

void IpcServer::stopAbandonedProcesses()
{
    for (auto it = m_processes.constBegin(); it != m_processes.constEnd(); ++it) {
        if (it.value().ipcProcess) {
            it.value().ipcProcess->stopAbandoned();
        }
    }
}

int IpcServer::routeAddList(const QString &gw, const QStringList &ips)
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::routeAddList";
#endif

    return Router::routeAddList(gw, ips);
}

bool IpcServer::clearSavedRoutes()
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::clearSavedRoutes";
#endif

    return Router::clearSavedRoutes();
}

bool IpcServer::routeDeleteList(const QString &gw, const QStringList &ips)
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::routeDeleteList";
#endif

    return Router::routeDeleteList(gw, ips);
}

bool IpcServer::flushDns()
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::flushDns";
#endif

    return Router::flushDns();
}

void IpcServer::resetIpStack()
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::resetIpStack";
#endif

    Router::resetIpStack();
}

bool IpcServer::checkAndInstallDriver()
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::checkAndInstallDriver";
#endif

#ifdef Q_OS_WIN
    return TapController::checkAndSetup();
#else
    return true;
#endif
}

QStringList IpcServer::getTapList()
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::getTapList";
#endif

#ifdef Q_OS_WIN
    return TapController::getTapList();
#else
    return QStringList();
#endif
}

void IpcServer::cleanUp()
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::cleanUp";
#endif

    Logger::deInit();
    Logger::cleanUp();
}

void IpcServer::clearLogs()
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::clearLogs";
#endif

    Logger::clearLogs(true);
}

bool IpcServer::createTun(const QString &dev, const QString &subnet)
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::createTun";
#endif

    return Router::createTun(dev, subnet);
}

bool IpcServer::deleteTun(const QString &dev)
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::deleteTun";
#endif

    return Router::deleteTun(dev);
}

bool IpcServer::updateResolvers(const QString &ifname, const QList<QHostAddress> &resolvers)
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::updateResolvers";
#endif

    return Router::updateResolvers(ifname, resolvers);
}

bool IpcServer::restoreResolvers()
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::restoreResolvers";
#endif

    return Router::restoreResolvers();
}

bool IpcServer::StartRoutingIpv6()
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::StartRoutingIpv6";
#endif

    return Router::StartRoutingIpv6();
}

bool IpcServer::StopRoutingIpv6()
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::StopRoutingIpv6";
#endif

    return Router::StopRoutingIpv6();
}

void IpcServer::setLogsEnabled(bool enabled)
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::setLogsEnabled";
#endif

    if (enabled) {
        Logger::init(true);
    } else {
        Logger::deInit();
    }
}

bool IpcServer::startNetworkCheck(const QString& serverIpv4Gateway, const QString& deviceIpv4Address)
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::startNetworkCheck";
#endif

    m_pingHelper.start(serverIpv4Gateway, deviceIpv4Address);
    return true;
}

bool IpcServer::stopNetworkCheck()
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::stopNetworkCheck";
#endif

    m_pingHelper.stop();
    return true;
}

bool IpcServer::resetKillSwitchAllowedRange(QStringList ranges)
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::resetKillSwitchAllowedRange";
#endif

    return KillSwitch::instance()->resetAllowedRange(ranges);
}

bool IpcServer::addKillSwitchAllowedRange(QStringList ranges)
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::addKillSwitchAllowedRange";
#endif

    return KillSwitch::instance()->addAllowedRange(ranges);
}

bool IpcServer::disableAllTraffic()
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::disableAllTraffic";
#endif

    return KillSwitch::instance()->disableAllTraffic();
}

bool IpcServer::enableKillSwitch(const QJsonObject &configStr, int vpnAdapterIndex)
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::enableKillSwitch";
#endif

    return KillSwitch::instance()->enableKillSwitch(configStr, vpnAdapterIndex);
}

bool IpcServer::disableKillSwitch()
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::disableKillSwitch";
#endif

    return KillSwitch::instance()->disableKillSwitch();
}

bool IpcServer::enablePeerTraffic(const QJsonObject &configStr)
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::enablePeerTraffic";
#endif

    return KillSwitch::instance()->enablePeerTraffic(configStr);
}

bool IpcServer::refreshKillSwitch(bool enabled)
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::refreshKillSwitch";
#endif

    return KillSwitch::instance()->refresh(enabled);
}

bool IpcServer::xrayStart(const QString& cfg)
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::xrayStart";
#endif

    return Xray::getInstance().startXray(cfg);
}

bool IpcServer::xrayStop()
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::xrayStop";
#endif

    return Xray::getInstance().stopXray();
}
