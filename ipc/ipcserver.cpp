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
#include <QTimer>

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


namespace {
// NvoVPN (D-12): сколько каналов процессов служба держит одновременно. Приложению нужен один (tun2socks на время
// подключения по VLESS), при переподключении ненадолго два.
constexpr int kMaxProcessChannels = 16;
// Сколько ждать подключения приложения к только что открытому каналу. Оно подключается сразу, за миллисекунды.
constexpr int kProcessChannelClientWaitMs = 30000;
} // namespace

IpcServer::IpcServer(QObject *parent) : IpcInterfaceSource(parent)
{
    connect(&m_pingHelper, &PingHelper::connectionLose, this, &IpcServer::connectionLose);
}

int IpcServer::createPrivilegedProcess()
{
#ifdef MZ_DEBUG
    qDebug() << "IpcServer::createPrivilegedProcess";
#endif

    // NvoVPN (D-12): предел числа каналов. Раньше записи о каналах не удалялись никогда и предела не было: каждая
    // просьба оставляла в службе слушателя, узел удалённых объектов и объект процесса до её перезапуска. Просьбами
    // подряд можно было исчерпать память и описатели службы — и VPN на машине вместе с ней. Теперь закрытые каналы
    // убираются (см. releaseProcessChannel), а лишняя просьба получает отказ.
    if (m_processes.size() >= kMaxProcessChannels) {
        qWarning() << "Too many process channels are open:" << m_processes.size();
        return amnezia::ipcProcessChannelFailed;
    }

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
    QObject::connect(pd.localServer.data(), &QLocalServer::newConnection, this, [this, pd, processId]() {
        qDebug() << "IpcServer new connection";
        QLocalSocket *socket = pd.localServer->nextPendingConnection();
        // 01.10.2026 (аудит D-12): каналы привилегированных процессов — тоже только для нашего NvoVPN.exe.
        if (!amnezia::ipcPeerIsTrusted(socket)) {
            socket->abort();
            socket->deleteLater();
            return;
        }
        amnezia::IpcSessionWatch::instance().clientConnected(socket, amnezia::ipcPeerProcessId(socket));
        // NvoVPN (D-12): канал обслуживает одно подключение. Закрылось оно — процессом больше никто не управляет:
        // останавливаем его, если он ещё работает, и убираем канал. Уборка отложена до возврата в цикл событий:
        // удалять узел удалённых объектов прямо из сигнала его же соединения нельзя.
        QObject::connect(socket, &QLocalSocket::disconnected, this, [this, processId]() {
            QMetaObject::invokeMethod(this, [this, processId]() { releaseProcessChannel(processId); }, Qt::QueuedConnection);
        });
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

    // NvoVPN (D-12): приложение так и не подключилось к каналу — убираем его. После первого принятого подключения
    // канал уже не слушает, по этому и видно, что подключение было. Срок привязан к слушателю: если канал убрали
    // раньше, он не сработает.
    QLocalServer *waitingListener = pd.localServer.data();
    QTimer::singleShot(kProcessChannelClientWaitMs, waitingListener, [this, processId, waitingListener]() {
        if (waitingListener->isListening()) {
            qWarning() << "No application has connected to the process channel" << processId << "- closing it";
            releaseProcessChannel(processId);
        }
    });

    m_processes.insert(processId, pd);

    return processId;
}

// NvoVPN (D-12): убрать канал процесса. Вызывается из цикла событий (не из сигналов объектов канала), когда
// подключение приложения к каналу закрылось либо так и не пришло. Повторный вызов для того же номера ничего не делает.
//
// Отсюда следует правило для всякого, кто пользуется каналом: процесс, запущенный через канал, живёт не дольше
// подключения приложения к этому каналу. Приложение должно держать канал открытым, пока процесс ему нужен.
// Сейчас служба запускает только tun2socks (ipc.h, permittedProcessPath), и приложение держит его канал до остановки
// туннеля. Код приложения для IKEv2 и OpenVPN открывает канал и сразу его отпускает, но служба этих программ не
// запускает вовсе. Если ей когда-нибудь разрешат вторую программу, которую запускают и отпускают, не дожидаясь
// конца, — здесь её убьют посреди работы: тогда вызывающий должен дождаться завершения, прежде чем закрыть канал.
void IpcServer::releaseProcessChannel(int processId)
{
    const auto it = m_processes.find(processId);
    if (it == m_processes.end()) {
        return;
    }
    ProcessDescriptor pd = it.value();
    m_processes.erase(it);

    // Процесс, который приложение оставило работать, держит сетевой адаптер: завершаем и ждём его выхода.
    if (pd.ipcProcess) {
        pd.ipcProcess->stopAbandoned();
    }
    if (pd.localServer) {
        pd.localServer->close();
        // В замыканиях этих связей лежат копии описателя: пока связи целы, объекты канала не освободятся.
        QObject::disconnect(pd.localServer.data(), nullptr, this, nullptr);
    }
    if (pd.serverNode) {
        QObject::disconnect(pd.serverNode.data(), nullptr, this, nullptr);
    }
    qDebug() << "IpcServer: the process channel" << processId << "is closed, channels left:" << m_processes.size();
    // Последняя ссылка на объекты канала — pd; они удаляются при выходе отсюда: слушатель (с ним соединение),
    // затем узел удалённых объектов, затем объект процесса — в порядке, обратном объявлению полей описателя.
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
