#include "vpnConnection.h"

#include <QDebug>
#include <QEventLoop>
#include <QFile>
#include <QHostInfo>
#include <QJsonObject>
#include <QObject>
#include <QSharedPointer>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <core/configurators/openVpnConfigurator.h>
#include <core/configurators/wireguardConfigurator.h>

#ifdef AMNEZIA_DESKTOP
    #include "core/utils/ipcClient.h"
    #include <core/protocols/wireGuardProtocol.h>
    #include <QElapsedTimer>
    #include <QScopeGuard>
    #include <QThread>
#endif

#ifdef Q_OS_ANDROID
    #include "platforms/android/android_controller.h"
    #include <QThread>

#endif

#if defined(Q_OS_IOS) || defined(MACOS_NE)
    #include "platforms/ios/ios_controller.h"
#endif

#include "core/utils/networkUtilities.h"
#include "core/utils/serverConfigUtils.h"
#include "vpnConnection.h"

using namespace ProtocolUtils;

#ifdef AMNEZIA_DESKTOP
namespace {
    // Дольше этого туннель, остановленный на время проверки связи, остановленным не остаётся: если его за это время
    // не запустили, не сняли и не заменили, слой запускает его сам. Проверка занимает секунды; это страховка на
    // случай, когда тот, кто просил остановку, о ней забыл (его шаг отменили, а операции слоя за этим не последовало).
    constexpr int kSuspendedTunnelMaxMs = 30000;
}

#endif
VpnConnection::VpnConnection(SecureServersRepository* serversRepository, SecureAppSettingsRepository* appSettingsRepository, QObject *parent)
    : QObject(parent), m_serversRepository(serversRepository), m_appSettingsRepository(appSettingsRepository), m_checkTimer(this)
{
#if defined(Q_OS_IOS) || defined(MACOS_NE)
    m_checkTimer.setInterval(1000);
    connect(IosController::Instance(), &IosController::connectionStateChanged, this, &VpnConnection::setConnectionState);
    connect(IosController::Instance(), &IosController::bytesChanged, this, &VpnConnection::onBytesChanged);
#endif
}

VpnConnection::~VpnConnection()
{
}

void VpnConnection::onBytesChanged(quint64 receivedBytes, quint64 sentBytes)
{
    emit bytesChanged(receivedBytes, sentBytes);
}

void VpnConnection::onKillSwitchModeChanged(bool enabled)
{
#ifdef AMNEZIA_DESKTOP
    IpcClient::withInterface([enabled](QSharedPointer<IpcInterfaceReplica> iface){
        QRemoteObjectPendingReply<bool> reply = iface->refreshKillSwitch(enabled);
        if (reply.waitForFinished() && reply.returnValue())
            qDebug() << "VpnConnection::onKillSwitchModeChanged: Killswitch refreshed";
        else
            qWarning() << "VpnConnection::onKillSwitchModeChanged: Failed to execute remote refreshKillSwitch call";
    });
#endif
}

void VpnConnection::onConnectionStateChanged(Vpn::ConnectionState state)
{
#ifdef AMNEZIA_DESKTOP
    if (!m_serversRepository || !m_appSettingsRepository) {
        qCritical() << "VpnConnection::onConnectionStateChanged: repositories not initialized";
        return;
    }

    const QString defaultServerId = m_serversRepository->defaultServerId();
    DockerContainer container = DockerContainer::None;
    switch (m_serversRepository->serverKind(defaultServerId)) {
    case serverConfigUtils::ConfigType::SelfHostedAdmin: {
        const auto cfg = m_serversRepository->selfHostedAdminConfig(defaultServerId);
        if (cfg.has_value()) {
            container = cfg->defaultContainer;
        }
        break;
    }
    case serverConfigUtils::ConfigType::SelfHostedUser: {
        const auto cfg = m_serversRepository->selfHostedUserConfig(defaultServerId);
        if (cfg.has_value()) {
            container = cfg->defaultContainer;
        }
        break;
    }
    case serverConfigUtils::ConfigType::Native: {
        const auto cfg = m_serversRepository->nativeConfig(defaultServerId);
        if (cfg.has_value()) {
            container = cfg->defaultContainer;
        }
        break;
    }
    case serverConfigUtils::ConfigType::AmneziaPremiumV2:
    case serverConfigUtils::ConfigType::AmneziaFreeV3:
    case serverConfigUtils::ConfigType::ExternalPremium: {
        const auto cfg = m_serversRepository->apiV2Config(defaultServerId);
        if (cfg.has_value()) {
            container = cfg->defaultContainer;
        }
        break;
    }
    case serverConfigUtils::ConfigType::AmneziaPremiumV1:
    case serverConfigUtils::ConfigType::AmneziaFreeV2:
        break;
    case serverConfigUtils::ConfigType::Invalid:
    default:
        break;
    }

    IpcClient::withInterface([&](QSharedPointer<IpcInterfaceReplica> iface) {
        switch (state) {
            case Vpn::ConnectionState::Connected: {
                const QWeakPointer<VpnProtocol> protocolAtEntry = m_vpnProtocol;
                iface->resetIpStack();

                auto flushDns = iface->flushDns();
                if (flushDns.waitForFinished() && flushDns.returnValue())
                    qDebug() << "VpnConnection::onConnectionStateChanged: Successfully flushed DNS";
                else
                    qWarning() << "VpnConnection::onConnectionStateChanged: Failed to flush DNS";

                // 22.12.2026: ожидание ответа службы крутит вложенный цикл событий, и в нём может выполниться
                // отключение («Отключить» в тот миг, когда туннель только что поднялся). Протокола тогда уже нет —
                // раньше строки ниже обращались к нему по пустому указателю. Маршруты снятого туннеля не нужны.
                if (m_vpnProtocol.isNull() || protocolAtEntry.toStrongRef() != m_vpnProtocol) {
                    break;
                }

                if (!ContainerUtils::isAwgContainer(container) && container != DockerContainer::WireGuard) {
                    QString dns1 = m_vpnConfiguration.value(configKey::dns1).toString();
                    QString dns2 = m_vpnConfiguration.value(configKey::dns2).toString();

#ifdef Q_OS_MACOS
                    if (!m_appSettingsRepository->isSitesSplitTunnelingEnabled() || m_appSettingsRepository->routeMode() != amnezia::RouteMode::VpnAllExceptSites) {
                        iface->routeAddList(m_vpnProtocol->vpnGateway(), QStringList() << dns1 << dns2);
                    }
#else
                    iface->routeAddList(m_vpnProtocol->vpnGateway(), QStringList() << dns1 << dns2);
#endif

                    if (m_appSettingsRepository->isSitesSplitTunnelingEnabled()) {
                        iface->routeDeleteList(m_vpnProtocol->vpnGateway(), QStringList() << "0.0.0.0");
                        RouteMode routeMode = m_appSettingsRepository->routeMode();
                        if (routeMode == amnezia::RouteMode::VpnOnlyForwardSites) {
                            QTimer::singleShot(1000, m_vpnProtocol.data(), [this, routeMode]() {
                                // Туннель за эту секунду могли снять: указатель на протокол в слое уже пуст, а сам
                                // объект ещё жив — его деструктор ждёт службу, и таймер срабатывает в этом ожидании.
                                // Раньше строка ниже обращалась по пустому указателю, и приложение падало.
                                // Если же туннель ещё только снимается или упал сам (состояние слоя уже не
                                // «подключено»), маршруты сайтов в него добавлять тоже незачем.
                                if (m_vpnProtocol.isNull() || m_connectionState != Vpn::ConnectionState::Connected) {
                                    return;
                                }
                                addSitesRoutes(m_vpnProtocol->vpnGateway(), routeMode);
                            });
                        } else if (routeMode == amnezia::RouteMode::VpnAllExceptSites) {
                            iface->routeAddList(m_vpnProtocol->vpnGateway(), QStringList() << "0.0.0.0/1");
                            iface->routeAddList(m_vpnProtocol->vpnGateway(), QStringList() << "128.0.0.0/1");

                            iface->routeAddList(m_vpnProtocol->routeGateway(), QStringList() << remoteAddress());
#ifdef Q_OS_MACOS
                            iface->routeAddList(m_vpnProtocol->routeGateway(), QStringList() << dns1 << dns2);
#endif
                            addSitesRoutes(m_vpnProtocol->routeGateway(), routeMode);
                        }
                    }
                }
            } break;
            case Vpn::ConnectionState::Disconnected:
            case Vpn::ConnectionState::Error: {
                auto flushDns = iface->flushDns();
                if (flushDns.waitForFinished() && flushDns.returnValue())
                    qDebug() << "VpnConnection::onConnectionStateChanged: Successfully flushed DNS";
                else
                    qWarning() << "VpnConnection::onConnectionStateChanged: Failed to flush DNS";

                auto clearSavedRoutes = iface->clearSavedRoutes();
                if (clearSavedRoutes.waitForFinished() && clearSavedRoutes.returnValue())
                    qDebug() << "VpnConnection::onConnectionStateChanged: Successfully cleared saved routes";
                else
                    qWarning() << "VpnConnection::onConnectionStateChanged: Failed to clear saved routes";
            } break;
            default:
                break;
        }
    });
#endif

#if defined(Q_OS_IOS) || defined(MACOS_NE)
    if (state == Vpn::ConnectionState::Connected ||
        state == Vpn::ConnectionState::Connecting ||
        state == Vpn::ConnectionState::Reconnecting) {
        m_checkTimer.start();
    } else {
        m_checkTimer.stop();
    }
#endif
}

const QString &VpnConnection::remoteAddress() const
{
    return m_remoteAddress;
}

void VpnConnection::setRepositories(SecureServersRepository* serversRepository, SecureAppSettingsRepository* appSettingsRepository)
{
    m_serversRepository = serversRepository;
    m_appSettingsRepository = appSettingsRepository;
}

void VpnConnection::addSitesRoutes(const QString &gw, amnezia::RouteMode mode)
{
#ifdef AMNEZIA_DESKTOP
    if (!m_appSettingsRepository) {
        qCritical() << "VpnConnection::addSitesRoutes: repositories not initialized";
        return;
    }

    QStringList ips;
    QStringList sites;
    const QVariantMap &m = m_appSettingsRepository->vpnSites(mode);
    for (auto i = m.constBegin(); i != m.constEnd(); ++i) {
        if (NetworkUtilities::checkIpSubnetFormat(i.key())) {
            ips.append(i.key());
        } else {
            if (NetworkUtilities::checkIpSubnetFormat(i.value().toString())) {
                ips.append(i.value().toString());
            }
            sites.append(i.key());
        }
    }
    ips.removeDuplicates();

    IpcClient::withInterface([&](QSharedPointer<IpcInterfaceReplica> iface) {
        iface->routeAddList(gw, ips);
    });

    // re-resolve domains
    for (const QString &site : sites) {
        const auto &cbResolv = [this, site, gw, mode, ips](const QHostInfo &hostInfo) {
            const QList<QHostAddress> &addresses = hostInfo.addresses();
            QString ipv4Addr;
            for (const QHostAddress &addr : hostInfo.addresses()) {
                if (addr.protocol() == QAbstractSocket::NetworkLayerProtocol::IPv4Protocol) {
                    const QString &ip = addr.toString();
                    // qDebug() << "VpnConnection::addSitesRoutes updating site" << site << ip;
                    if (!ips.contains(ip)) {
                        IpcClient::withInterface([&gw, &ip](QSharedPointer<IpcInterfaceReplica> iface) {
                            iface->routeAddList(gw, QStringList() << ip);
                        });
                        m_appSettingsRepository->addVpnSite(mode, site, ip);
                    }
                    IpcClient::withInterface([](QSharedPointer<IpcInterfaceReplica> iface) {
                        auto reply = iface->flushDns();
                        if (reply.waitForFinished() || !reply.returnValue())
                            qWarning() << "VpnConnection::addSitesRoutes: Failed to flush DNS";
                    });
                    break;
                }
            }
        };
        QHostInfo::lookupHost(site, this, cbResolv);
    }
#endif
}

QSharedPointer<VpnProtocol> VpnConnection::vpnProtocol() const
{
    return m_vpnProtocol;
}

void VpnConnection::disconnectSlots()
{
#ifdef AMNEZIA_DESKTOP
    // Вызывается только при выходе из приложения. Подключения и переподключения, которые ещё стоят в очереди,
    // выполнять уже незачем: следом придёт отключение, и поднятый на миг туннель тут же пришлось бы снимать.
    for (qsizetype i = m_operationQueue.size() - 1; i >= 0; --i) {
        if (m_operationQueue.at(i).kind != QueuedOperation::Kind::Disconnect) {
            m_operationQueue.removeAt(i);
        }
    }
    if (m_operationDepth == 0 && m_operationQueue.isEmpty()) {
        m_operationsIdle.store(true);
    }
#endif
    if (m_vpnProtocol) {
        m_vpnProtocol->disconnect();
    }
}

ErrorCode VpnConnection::lastError() const
{
#ifdef Q_OS_ANDROID
    return ErrorCode::AndroidError;
#endif

    if (const ErrorCode startError = m_startError.load(); startError != ErrorCode::NoError) {
        return startError;   // start() вернул ошибку: у самого протокола она не записана
    }

    if (m_vpnProtocol.isNull()) {
        return ErrorCode::InternalError;
    }

    return m_vpnProtocol.data()->lastError();
}

Vpn::ConnectionState VpnConnection::connectionState() const
{
    return m_connectionState;
}

#ifdef AMNEZIA_DESKTOP
VpnConnection::OperationScope::OperationScope(VpnConnection *connection) : m_connection(connection)
{
    ++m_connection->m_operationDepth;
    m_connection->m_operationsIdle.store(false);
}

VpnConnection::OperationScope::~OperationScope()
{
    if (--m_connection->m_operationDepth > 0) {
        return;
    }
    if (m_connection->m_operationQueue.isEmpty()) {
        m_connection->m_operationsIdle.store(true);
    } else {
        // Не выполняем следующую операцию прямо здесь: этот код может стоять на стеке внутри обработчика самого
        // протокола (состояние приходит его сигналом), а отключение удаляет объект протокола. Следующая операция
        // начнётся из цикла событий, когда стек развернётся.
        m_connection->scheduleOperationQueue();
    }
}

bool VpnConnection::enqueueIfBusy(const QueuedOperation &operation)
{
    if (m_dispatchingFromQueue) {
        m_dispatchingFromQueue = false;   // эту операцию вызвала сама очередь: её черёд настал
        return false;
    }
    // Слой свободен, только если на стеке ничего нет и очередь пуста. При непустой очереди новая операция встаёт
    // в её конец, даже если в этот миг ничего не выполняется (следующая из очереди ещё ждёт своего события):
    // иначе команда, пришедшая позже, обогнала бы стоящие в очереди.
    // Подключение и переподключение ждут и тогда, когда на стеке стоит остановка туннеля, начатая самим протоколом
    // (VLESS снимает туннель из обработчика процесса tun2socks и ждёт службу): слой в этот миг ничем не занят, но
    // остаток той остановки снял бы новый туннель. Отключению такая остановка не мешает.
    const bool tunnelStopOnStack = operation.kind != QueuedOperation::Kind::Disconnect && VpnProtocol::stopsOnStack() > 0;
    if (m_operationDepth == 0 && m_operationQueue.isEmpty() && !tunnelStopOnStack) {
        return false;
    }
    if (operation.kind == QueuedOperation::Kind::Reconnect) {
        // Переподключение имеет смысл, только если в миг сигнала туннель был поднят. Так было и раньше: сигнал
        // смены сети или пробуждения, пришедший во время подъёма, снятия или другого переподключения, отбрасывался.
        // Проверяем сейчас, а не когда дойдёт очередь: иначе сигнал, пришедший во время обработки «подключено»,
        // запустил бы второе переподключение сразу после первого.
        if (m_vpnProtocol.isNull() || m_connectionState != Vpn::ConnectionState::Connected) {
            qDebug() << "VpnConnection: a reconnect signal is ignored, the tunnel is not in the connected state";
            return true;
        }
        if (!m_operationQueue.isEmpty() && m_operationQueue.last().kind == QueuedOperation::Kind::Reconnect) {
            return true;   // такое же переподключение уже стоит в очереди последним
        }
    }
    if (operation.kind == QueuedOperation::Kind::Disconnect) {
        // Второе «отключить» подряд (двойное нажатие) ничего не добавляет: первое либо уже снимает туннель, либо
        // стоит в очереди последним.
        const bool alreadyRequested = m_operationQueue.isEmpty()
                ? m_disconnectRunning
                : m_operationQueue.last().kind == QueuedOperation::Kind::Disconnect;
        if (alreadyRequested) {
            qDebug() << "VpnConnection: the layer is busy, a repeated disconnect request is dropped";
            return true;
        }
    }
    m_operationQueue.append(operation);
    m_operationsIdle.store(false);
    qDebug() << "VpnConnection: the layer is busy, the operation is queued; queue length" << m_operationQueue.size();
    if (m_operationDepth == 0) {
        scheduleOperationQueue();   // на стеке ничего нет: очередь разбирает событие (обычно оно уже назначено)
    }
    return true;
}

bool VpnConnection::supersededByQueuedOperation() const
{
    for (const QueuedOperation &operation : m_operationQueue) {
        if (operation.kind != QueuedOperation::Kind::Reconnect) {
            return true;   // «отключить» или новое «подключить»; переподключение итог попытки не отменяет
        }
    }
    return false;
}

void VpnConnection::scheduleOperationQueue()
{
    if (m_drainScheduled) {
        return;
    }
    m_drainScheduled = true;
    QMetaObject::invokeMethod(this, [this]() { runOperationQueue(); }, Qt::QueuedConnection);
}

void VpnConnection::runOperationQueue()
{
    m_drainScheduled = false;
    if (m_operationDepth > 0) {
        return;   // слой снова занят (например, обрабатывает состояние от протокола): очередь запустит конец этой работы
    }
    if (m_operationQueue.isEmpty()) {
        m_operationsIdle.store(true);
        return;
    }
    if (m_operationQueue.first().kind != QueuedOperation::Kind::Disconnect && VpnProtocol::stopsOnStack() > 0) {
        // Это событие пришло во вложенный цикл остановки туннеля, которую ведёт сам протокол (см. enqueueIfBusy()):
        // подключение начнётся, когда она закончится. Конец такой остановки слою ничем не сообщается — проверяем сами.
        m_drainScheduled = true;
        QTimer::singleShot(15, this, [this]() { runOperationQueue(); });
        return;
    }
    // Одна операция за раз: когда она закончится, её OperationScope запустит следующую.
    const QueuedOperation operation = m_operationQueue.takeFirst();
    m_dispatchingFromQueue = true;
    switch (operation.kind) {
    case QueuedOperation::Kind::Connect:
        connectToVpn(operation.serverId, operation.container, operation.vpnConfiguration);
        break;
    case QueuedOperation::Kind::Disconnect:
        disconnectFromVpn();
        break;
    case QueuedOperation::Kind::Reconnect:
        reconnectToVpn();
        break;
    }
    m_dispatchingFromQueue = false;
}

bool VpnConnection::waitForOperationsFinished(int timeoutMs) const
{
    QElapsedTimer timer;
    timer.start();
    while (!m_operationsIdle.load()) {
        if (timer.elapsed() >= timeoutMs) {
            return false;
        }
        QThread::msleep(10);
    }
    return true;
}
#endif

void VpnConnection::connectToVpn(const QString &serverId, DockerContainer container, const QJsonObject &vpnConfiguration)
{
#ifdef AMNEZIA_DESKTOP
    {
        QueuedOperation operation;
        operation.kind = QueuedOperation::Kind::Connect;
        operation.serverId = serverId;
        operation.container = container;
        operation.vpnConfiguration = vpnConfiguration;
        if (enqueueIfBusy(operation)) {
            return;
        }
    }
    const OperationScope operationScope(this);
    m_tunnelSuspended = false;   // прежним туннелем распоряжается новое подключение
#endif

    m_startError = ErrorCode::NoError;   // новая попытка: ошибка запуска прошлой к ней не относится

    if (!m_appSettingsRepository || !m_serversRepository) {
        qCritical() << "VpnConnection::connectToVpn: repositories not initialized";
        setConnectionState(Vpn::ConnectionState::Error);
        return;
    }

    qDebug() << QString("Trying to connect to VPN, server id is %1, container is %2, route mode is")
                        .arg(serverId)
                        .arg(ContainerUtils::containerToString(container))
             << m_appSettingsRepository->routeMode();

    m_remoteAddress = NetworkUtilities::getIPAddress(vpnConfiguration.value(configKey::hostName).toString());
    setConnectionState(Vpn::ConnectionState::Connecting);

    m_vpnConfiguration = vpnConfiguration;

#ifdef AMNEZIA_DESKTOP
    if (m_vpnProtocol) {
        // Прежний объект протокола остаётся после неудачной попытки (по нему окно читает код ошибки) и при
        // подключении поверх действующего туннеля. Раньше от него отсоединялся только сигнал ошибки, и его stop()
        // объявлял «отключено» уже после объявленного «подключение»: окно видело «подключение → отключено →
        // подключено», а оркестратор мог принять это «отключено» за провал новой попытки и уйти на запасной путь.
        // Теперь прежний протокол отсоединяется от слоя целиком. Уборку, которую делала обработка его «отключено»
        // (сброс DNS, очистка сохранённых маршрутов), выполняем сами — в том же месте и при том же условии.
        const bool oldTunnelWasDown = m_vpnProtocol->isDisconnected();
        disconnect(m_vpnProtocol.data(), nullptr, this, nullptr);
        m_vpnProtocol->stop();
        if (!oldTunnelWasDown) {
            onConnectionStateChanged(Vpn::ConnectionState::Disconnected);
        }
        m_vpnProtocol.reset();
    }
    appendKillSwitchConfig();
#endif

    appendSplitTunnelingConfig();

#if !defined(Q_OS_ANDROID) && !defined(Q_OS_IOS) && !defined(MACOS_NE)
    m_vpnProtocol.reset(VpnProtocol::factory(container, m_vpnConfiguration));
    if (!m_vpnProtocol) {
        setConnectionState(Vpn::ConnectionState::Error);
        return;
    }
    m_vpnProtocol->prepare();
#elif defined Q_OS_ANDROID
    androidVpnProtocol = createDefaultAndroidVpnProtocol();
    createAndroidConnections();

    m_vpnProtocol.reset(androidVpnProtocol);
#elif defined Q_OS_IOS || defined(MACOS_NE)
    Proto proto = ContainerUtils::defaultProtocol(container);
    IosController::Instance()->connectVpn(proto, m_vpnConfiguration);
    connect(&m_checkTimer, &QTimer::timeout, IosController::Instance(), &IosController::checkStatus);
    return;
#endif

    createProtocolConnections();

    if (ErrorCode err = m_vpnProtocol->start(); err != ErrorCode::NoError) {
#ifdef AMNEZIA_DESKTOP
        if (supersededByQueuedOperation()) {
            // Пока попытка ждала службу, человек нажал «Отключить» либо начато новое подключение — оно стоит в
            // очереди и выполнится следующим. Ошибку отменённой попытки не показываем: так было и раньше, когда
            // отключение выполнялось прямо в этом ожидании и запуск после него выходил без ошибки.
            qWarning() << "VpnConnection: the start failed with code" << static_cast<int>(err)
                       << "but the attempt is superseded by a queued operation, the error is not reported";
            return;
        }
#endif
        m_startError = err;   // до смены состояния: окно ошибки спросит код сразу по ней
        setConnectionState(Vpn::ConnectionState::Error);
        emit vpnProtocolError(err);
    }
}

void VpnConnection::createProtocolConnections()
{
    connect(m_vpnProtocol.data(), &VpnProtocol::protocolError, this, &VpnConnection::vpnProtocolError);
    connect(m_vpnProtocol.data(), &VpnProtocol::connectionStateChanged, this, &VpnConnection::setConnectionState);
    connect(m_vpnProtocol.data(), SIGNAL(bytesChanged(quint64, quint64)), this, SLOT(onBytesChanged(quint64, quint64)));

#ifdef AMNEZIA_DESKTOP
    // Сигналы службы «сменилась сеть» и «пробуждение» идут от одного и того же объекта связи со службой на всё время
    // работы приложения, а эта функция зовётся при каждом новом подключении. Раньше подписка каждый раз добавлялась
    // заново и не снималась: после N подключений одно пробуждение вызывало reconnectToVpn N раз подряд. Первый вызов
    // отрабатывал, остальные отбрасывались, но с каждым подключением их становилось больше. Теперь связь одна.
    IpcClient::withInterface([this](QSharedPointer<IpcInterfaceReplica> rep) {
        const auto queuedOnce = static_cast<Qt::ConnectionType>(Qt::QueuedConnection | Qt::UniqueConnection);
        connect(rep.data(), &IpcInterfaceReplica::networkChanged, this, &VpnConnection::reconnectToVpn, queuedOnce);
        connect(rep.data(), &IpcInterfaceReplica::wakeup, this, &VpnConnection::reconnectToVpn, queuedOnce);
    });
#endif
}

void VpnConnection::appendKillSwitchConfig()
{
    if (!m_appSettingsRepository) {
        qCritical() << "VpnConnection::appendKillSwitchConfig: repositories not initialized";
        return;
    }

    m_vpnConfiguration.insert(configKey::killSwitchOption, QVariant(m_appSettingsRepository->isKillSwitchEnabled()).toString());
    m_vpnConfiguration.insert(configKey::allowedDnsServers, QVariant(m_appSettingsRepository->getAllowedDnsServers()).toJsonValue());
}

void VpnConnection::appendSplitTunnelingConfig()
{
    if (!m_appSettingsRepository) {
        qCritical() << "VpnConnection::appendSplitTunnelingConfig: repositories not initialized";
        return;
    }

    bool allowSiteBasedSplitTunneling = true;

    // this block is for old native configs and for old self-hosted configs
    auto protocolName = m_vpnConfiguration.value(configKey::vpnProto).toString();
    if (protocolName == ProtocolUtils::protoToString(Proto::Awg) || protocolName == ProtocolUtils::protoToString(Proto::WireGuard)) {
        allowSiteBasedSplitTunneling = false;
        auto configData = m_vpnConfiguration.value(protocolName + "_config_data").toObject();
        if (configData.value(configKey::allowedIps).isString()) {
            QJsonArray allowedIpsJsonArray = QJsonArray::fromStringList(configData.value(configKey::allowedIps).toString().split(", "));
            configData.insert(configKey::allowedIps, allowedIpsJsonArray);
            m_vpnConfiguration.insert(protocolName + "_config_data", configData);
        } else if (configData.value(configKey::allowedIps).isUndefined()) {
            auto nativeConfig = configData.value(configKey::config).toString();
            auto nativeConfigLines = nativeConfig.split("\n");
            for (auto &line : nativeConfigLines) {
                if (line.contains("AllowedIPs")) {
                    auto allowedIpsString = line.split(" = ");
                    if (allowedIpsString.size() < 1) {
                        break;
                    }
                    QJsonArray allowedIpsJsonArray = QJsonArray::fromStringList(allowedIpsString.at(1).split(", "));
                    configData.insert(configKey::allowedIps, allowedIpsJsonArray);
                    m_vpnConfiguration.insert(protocolName + "_config_data", configData);
                    break;
                }
            }
        }

        if (configData.value(configKey::persistentKeepAlive).isUndefined()) {
            auto nativeConfig = configData.value(configKey::config).toString();
            auto nativeConfigLines = nativeConfig.split("\n");
            for (auto &line : nativeConfigLines) {
                if (line.contains("PersistentKeepalive")) {
                    auto persistentKeepaliveString = line.split(" = ");
                    if (persistentKeepaliveString.size() < 1) {
                        break;
                    }
                    configData.insert(configKey::persistentKeepAlive, persistentKeepaliveString.at(1));
                    m_vpnConfiguration.insert(protocolName + "_config_data", configData);
                    break;
                }
            }
        }

        QJsonArray allowedIpsJsonArray = configData.value(configKey::allowedIps).toArray();
        if (allowedIpsJsonArray.contains("0.0.0.0/0") && allowedIpsJsonArray.contains("::/0")) {
            allowSiteBasedSplitTunneling = true;
        }
    }

    amnezia::RouteMode routeMode = amnezia::RouteMode::VpnAllSites;
    QJsonArray sitesJsonArray;
    if (m_appSettingsRepository->isSitesSplitTunnelingEnabled()) {
        routeMode = m_appSettingsRepository->routeMode();

        if (allowSiteBasedSplitTunneling) {
            QStringList sites;
            const QVariantMap &m = m_appSettingsRepository->vpnSites(routeMode);
            for (auto i = m.constBegin(); i != m.constEnd(); ++i) {
                if (NetworkUtilities::checkIpSubnetFormat(i.key())) {
                    sites.append(i.key());
                } else if (NetworkUtilities::checkIpSubnetFormat(i.value().toString())) {
                    sites.append(i.value().toString());
                }
            }
            sites.removeDuplicates();
            for (const auto &site : sites) {
                sitesJsonArray.append(site);
            }

            if (sitesJsonArray.isEmpty()) {
                routeMode = amnezia::RouteMode::VpnAllSites;
            } else if (routeMode == amnezia::RouteMode::VpnOnlyForwardSites) {
                // Allow traffic to Amnezia DNS
                sitesJsonArray.append(m_vpnConfiguration.value(configKey::dns1).toString());
                sitesJsonArray.append(m_vpnConfiguration.value(configKey::dns2).toString());
            }
        }
    }

    m_vpnConfiguration.insert(configKey::splitTunnelType, routeMode);
    m_vpnConfiguration.insert(configKey::splitTunnelSites, sitesJsonArray);

    amnezia::AppsRouteMode appsRouteMode = amnezia::AppsRouteMode::VpnAllApps;
    QJsonArray appsJsonArray;
    if (m_appSettingsRepository->isAppsSplitTunnelingEnabled()) {
        appsRouteMode = m_appSettingsRepository->appsRouteMode();

        auto apps = m_appSettingsRepository->vpnApps(appsRouteMode);
        for (const auto &app : apps) {
            appsJsonArray.append(app.appPath.isEmpty() ? app.packageName : app.appPath);
        }

        if (appsJsonArray.isEmpty()) {
            appsRouteMode = amnezia::AppsRouteMode::VpnAllApps;
        }
    }

    m_vpnConfiguration.insert(configKey::appSplitTunnelType, appsRouteMode);
    m_vpnConfiguration.insert(configKey::splitTunnelApps, appsJsonArray);

    qDebug() << QString("Site split tunneling is %1, route mode is %2")
                        .arg(m_appSettingsRepository->isSitesSplitTunnelingEnabled() ? "enabled" : "disabled")
                        .arg(routeMode);
    qDebug() << QString("App split tunneling is %1, route mode is %2")
                        .arg(m_appSettingsRepository->isAppsSplitTunnelingEnabled() ? "enabled" : "disabled")
                        .arg(appsRouteMode);
}

#ifdef Q_OS_ANDROID
void VpnConnection::restoreConnection()
{
    createAndroidConnections();

    m_vpnProtocol.reset(androidVpnProtocol);

    createProtocolConnections();
}

void VpnConnection::createAndroidConnections()
{
    androidVpnProtocol = createDefaultAndroidVpnProtocol();

    connect(AndroidController::instance(), &AndroidController::connectionStateChanged, androidVpnProtocol,
            &AndroidVpnProtocol::setConnectionState);
    connect(AndroidController::instance(), &AndroidController::statisticsUpdated, androidVpnProtocol, &AndroidVpnProtocol::setBytesChanged);
}

AndroidVpnProtocol *VpnConnection::createDefaultAndroidVpnProtocol()
{
    return new AndroidVpnProtocol(m_vpnConfiguration);
}
#endif

QString VpnConnection::bytesPerSecToText(quint64 bytes)
{
    double mbps = bytes * 8 / 1e6;
    return QString("%1 %2").arg(QString::number(mbps, 'f', 2)).arg(tr("Mbps")); // Mbit/s
}

void VpnConnection::reconnectToVpn() {
#ifdef AMNEZIA_DESKTOP
    {
        QueuedOperation operation;
        operation.kind = QueuedOperation::Kind::Reconnect;
        if (enqueueIfBusy(operation)) {
            return;   // когда дойдёт очередь, условия ниже проверятся заново: переподключать, возможно, уже нечего
        }
    }
    const OperationScope operationScope(this);
#endif

    if (m_vpnProtocol.isNull())
        return;

    if (m_connectionState != Vpn::ConnectionState::Connected) {
        qWarning() << QString("Reconnect triggered on %1 during inappropriate state: %2; ignoring slot")
                              .arg(QMetaEnum::fromType<Vpn::ConnectionState>().valueToKey(m_connectionState));
        return;
    }

    qDebug() << "Reconnect triggered. Reconnecting to the server";

    setConnectionState(Vpn::ConnectionState::Reconnecting);

    m_startError = ErrorCode::NoError;
#ifdef AMNEZIA_DESKTOP
    const QWeakPointer<VpnProtocol> protocolAtEntry = m_vpnProtocol;
#endif
    m_vpnProtocol->stop();
#ifdef AMNEZIA_DESKTOP
    // 22.12.2026: stop() ждёт службу во вложенном цикле событий. Если за это время нажали «Отключить», протокола
    // уже нет — раньше следующая строка обращалась к нему по пустому указателю. Если началось новое подключение,
    // протокол уже другой и запущен — запускать его второй раз нельзя.
    if (m_vpnProtocol.isNull() || protocolAtEntry.toStrongRef() != m_vpnProtocol) {
        return;
    }
    // Пока снимали туннель, пришло «отключить» или новое «подключить» (стоит в очереди): поднимать туннель заново
    // незачем — следующая операция его тут же сняла бы. Раньше отключение, пришедшее в это ожидание, выполнялось
    // сразу, и до запуска дело тоже не доходило.
    if (supersededByQueuedOperation()) {
        return;
    }
#endif
    if (ErrorCode err = m_vpnProtocol->start(); err != ErrorCode::NoError) {
#ifdef AMNEZIA_DESKTOP
        if (supersededByQueuedOperation()) {
            qWarning() << "VpnConnection: the restart failed with code" << static_cast<int>(err)
                       << "but the reconnect is superseded by a queued operation, the error is not reported";
            return;
        }
#endif
        m_startError = err;
        setConnectionState(Vpn::ConnectionState::Error);
        emit vpnProtocolError(err);
    }
}

#ifdef AMNEZIA_DESKTOP
// 22.12.2026, срок рукопожатия AmneziaWG при переподключении (см. vpnConnection.h). В очередь эти две операции не
// встают: остановка нужна «сейчас либо никак» — если слой занят, значит туннелем уже распоряжается отключение, новое
// подключение либо обработка состояния, и вызывающий получает «нет». На время своей работы обе отмечают слой занятым,
// так что операции, пришедшие в ожидание службы, встают в очередь, как при обычном переподключении.
void VpnConnection::suspendReconnectingTunnel()
{
    if (m_vpnProtocol.isNull() || m_connectionState != Vpn::ConnectionState::Reconnecting || m_tunnelSuspended
            || m_operationDepth > 0 || !m_operationQueue.isEmpty() || VpnProtocol::stopsOnStack() > 0) {
        emit tunnelSuspendFinished(false);
        return;
    }
    const OperationScope operationScope(this);
    const QWeakPointer<VpnProtocol> protocolAtEntry = m_vpnProtocol;
    qInfo() << "VpnConnection: the reconnecting tunnel is stopped for a connectivity check, the protocol object is kept";
    // Протокол сообщит «отключено»; в «переподключении» слой окну его не передаёт (см. setConnectionState()) —
    // состояние слоя не меняется.
    m_vpnProtocol->stop();
    // Остановка ждёт службу: за это время могли нажать «Отключить» или начать новое подключение (стоят в очереди
    // и выполнятся следом) — тогда туннель уже не наш.
    if (m_vpnProtocol.isNull() || protocolAtEntry.toStrongRef() != m_vpnProtocol
            || m_connectionState != Vpn::ConnectionState::Reconnecting || supersededByQueuedOperation()) {
        emit tunnelSuspendFinished(false);
        return;
    }
    m_tunnelSuspended = true;
    const quint64 suspendNumber = ++m_suspendCount;
    QTimer::singleShot(kSuspendedTunnelMaxMs, this, [this, suspendNumber]() {
        if (m_tunnelSuspended && suspendNumber == m_suspendCount) {
            qWarning() << "VpnConnection: the tunnel stopped for the connectivity check was left stopped, starting it again";
            resumeReconnectingTunnel();
        }
    });
    emit tunnelSuspendFinished(true);
}

void VpnConnection::resumeReconnectingTunnel()
{
    if (!m_tunnelSuspended || m_vpnProtocol.isNull() || m_connectionState != Vpn::ConnectionState::Reconnecting) {
        // Туннелем уже распорядились: его сняли, заменили новым подключением либо слой ушёл из «переподключения».
        m_tunnelSuspended = false;
        emit tunnelResumeFinished(false);
        return;
    }
    if (m_operationDepth > 0 || !m_operationQueue.isEmpty() || VpnProtocol::stopsOnStack() > 0) {
        // Слой занят. Отключение или новое подключение снимут отметку остановки, и повтор кончится ответом «нет»;
        // обработка состояния просто закончится, и туннель запустится. Оставить туннель остановленным нельзя.
        QTimer::singleShot(100, this, &VpnConnection::resumeReconnectingTunnel);
        return;
    }
    const OperationScope operationScope(this);
    const QWeakPointer<VpnProtocol> protocolAtEntry = m_vpnProtocol;
    m_tunnelSuspended = false;
    m_startError = ErrorCode::NoError;
    qInfo() << "VpnConnection: the tunnel stopped for the connectivity check is started again";
    if (ErrorCode err = m_vpnProtocol->start(); err != ErrorCode::NoError) {
        if (m_vpnProtocol.isNull() || protocolAtEntry.toStrongRef() != m_vpnProtocol || supersededByQueuedOperation()) {
            emit tunnelResumeFinished(false);   // ошибка запуска уже никому не нужна: туннелем распоряжается другая операция
            return;
        }
        // Как при неудачном переподключении: ошибка запуска объявляется состоянием и сигналом.
        m_startError = err;
        setConnectionState(Vpn::ConnectionState::Error);
        emit vpnProtocolError(err);
        emit tunnelResumeFinished(false);
        return;
    }
    emit tunnelResumeFinished(true);
}

#endif
void VpnConnection::disconnectFromVpn()
{
#ifdef AMNEZIA_DESKTOP
    {
        QueuedOperation operation;
        operation.kind = QueuedOperation::Kind::Disconnect;
        if (enqueueIfBusy(operation)) {
            return;
        }
    }
    const OperationScope operationScope(this);
    m_disconnectRunning = true;
    const auto disconnectFinished = qScopeGuard([this]() { m_disconnectRunning = false; });
    m_tunnelSuspended = false;   // остановленный на время проверки туннель снимается совсем
#endif

#if defined(Q_OS_IOS) || defined(MACOS_NE)
    // iOS/macOS NE use IosController directly; m_vpnProtocol is not set there.
    IosController::Instance()->disconnectVpn();
    disconnect(&m_checkTimer, &QTimer::timeout, IosController::Instance(), &IosController::checkStatus);
#endif

    if (m_vpnProtocol.isNull()) {
        setConnectionState(Vpn::ConnectionState::Disconnected);
        return;
    }

    setConnectionState(Vpn::ConnectionState::Disconnecting);

#ifdef Q_OS_ANDROID
    auto *const connection = new QMetaObject::Connection;
    *connection = connect(AndroidController::instance(), &AndroidController::vpnStateChanged, this,
                          [this, connection](AndroidController::ConnectionState state) {
                              if (state == AndroidController::ConnectionState::DISCONNECTED) {
                                  setConnectionState(Vpn::ConnectionState::Disconnected);
                                  disconnect(*connection);
                                  delete connection;
                              }
                          });
#endif

    m_vpnProtocol->stop();

#if !defined(Q_OS_ANDROID) && !defined(AMNEZIA_DESKTOP)
    m_vpnProtocol->deleteLater();
#endif

#ifdef AMNEZIA_DESKTOP
    // Дальше объект протокола удаляется, и его деструктор снимает туннель ещё раз. Сигналы удаляемого протокола слою
    // уже не нужны: «отключено» он либо объявил в stop() выше, либо его объявит код ниже. Без этого «отключено»
    // объявлялось дважды, если состояние протокола за время снятия успело смениться (AmneziaWG: ответ о рукопожатии
    // пришёл уже во время отключения).
    if (m_vpnProtocol) {
        disconnect(m_vpnProtocol.data(), nullptr, this, nullptr);
    }
#endif

    m_vpnProtocol = nullptr;

#ifdef AMNEZIA_DESKTOP
    // 22.12.2026: «отключено» обычно объявляет сам протокол внутри stop(), и тогда здесь делать нечего. Но если
    // протокол к этому мигу уже был в состоянии «отключено», сигнала он не даёт: так бывает, когда «Отключить»
    // приходит во время переподключения (туннель уже снят и поднимается заново) либо вторым подряд. Состояние
    // тогда оставалось «отключение» навсегда, хотя туннель снят и протокола нет. Объявляем «отключено» сами.
    // То же при выходе из приложения: сигналы протокола к этому мигу уже отсоединены.
    // Только если протокола так и нет. Удаление прежнего протокола строкой выше тоже ждёт службу (его деструктор
    // снимает туннель ещё раз), и в этом ожидании может выполниться новое подключение: оно уже объявило
    // «подключение» и создало свой протокол. Состояние тогда принадлежит ему, «отключено» поверх объявлять нельзя.
    if (m_vpnProtocol.isNull() && m_connectionState != Vpn::ConnectionState::Disconnected) {
        setConnectionState(Vpn::ConnectionState::Disconnected);
    }
#endif
}

void VpnConnection::setConnectionState(Vpn::ConnectionState state) {
#ifdef AMNEZIA_DESKTOP
    // 22.12.2026, только настольная сборка со службой: там обработка «подключено» ждёт ответа службы, и за это
    // время подключение могут снять. Раньше «подключено» после этого всё равно выставлялось — поверх уже
    // объявленного «отключено»: экран показывал бы защиту при снятом туннеле. «Подключено» объявляет протокол;
    // если к концу обработки этого протокола уже нет либо вместо него другой, состояние устарело и не применяется.
    // Все остальные состояния применяются как раньше: отбрасывать их нельзя — например, после второго отключения,
    // пришедшего в обработку «отключено», другого «отключено» уже не будет (протокол в этом состоянии и сигнала
    // не даст). В остальных сборках обработка состояния ничего не ждёт, и код там прежний.
    // Обработка состояния ждёт службу, поэтому на её время слой считается занятым: подключение, отключение и
    // переподключение, пришедшие в этом ожидании, встают в очередь (см. m_operationQueue) и начинаются, когда
    // обработка закончится и стек развернётся. Иначе отключение удаляло бы объект протокола прямо из-под его же
    // обработчика, который и прислал это состояние.
    const OperationScope operationScope(this);
    // «Подключено», пришедшее, когда туннель уже снимается, устарело заранее: его не объявляем и работу по нему
    // (сброс сетевого стека, DNS, маршруты) не делаем. Так бывает у AmneziaWG: ответ службы туннеля о рукопожатии
    // приходит, когда отключение уже идёт и ждёт службу.
    if (state == Vpn::ConnectionState::Connected && m_disconnectRunning) {
        return;
    }
    // То же, когда туннель остановлен на время проверки связи (suspendReconnectingTunnel()): служба туннеля могла
    // отправить «рукопожатие есть» за миг до того, как разобрала остановку. Туннеля уже нет — «подключено» объявлять
    // нельзя; следом служба пришлёт «отключено», и слой останется в «переподключении».
    if (state == Vpn::ConnectionState::Connected && m_tunnelSuspended) {
        return;
    }
    const QWeakPointer<VpnProtocol> protocolAtEntry = m_vpnProtocol;
    onConnectionStateChanged(state);
    // «Ошибка» попытки, за которой в очереди уже стоит «отключить» или новое «подключить», окну не нужна так же,
    // как её «подключено» (ниже): следующая операция сама объявит новое состояние. Уборка по ошибке уже сделана.
    if (state == Vpn::ConnectionState::Error && supersededByQueuedOperation()) {
        return;
    }
    if (state == Vpn::ConnectionState::Connected) {
        const QSharedPointer<VpnProtocol> protocolNow = m_vpnProtocol;
        if (protocolNow.isNull() || protocolAtEntry.toStrongRef() != protocolNow) {
            return;
        }
        // За время обработки пришло «отключить» или новое «подключить» (стоит в очереди и выполнится следующим):
        // «подключено» этой попытки уже не нужно. Как и раньше, окно его не видит — следом идёт «отключение»
        // либо новое «подключение».
        if (supersededByQueuedOperation()) {
            return;
        }
        // За время обработки сам протокол мог уйти из состояния «подключено»: например, сообщить об ошибке (упал
        // tun2socks) — его «ошибка» применена во вложенном цикле раньше. «Подключено» поверх неё объявлять нельзя:
        // экран показывал бы защиту при неработающем туннеле. Применяем «подключено», только если протокол в нём
        // и остался.
        if (!protocolNow->isConnected()) {
            // Отдельный случай — переподключение: «отключено» от протокола, пришедшее во время этой обработки,
            // отброшено условием ниже (оно принимает его за остановку туннеля самим переподключением). Раз
            // «подключено» тоже не объявляется, применяем то «отключено» здесь, иначе состояние осталось бы
            // «переподключение» навсегда. Уборка по нему (сброс DNS, маршруты) уже сделана его обработкой.
            if (protocolNow->isDisconnected() && m_connectionState == Vpn::ConnectionState::Reconnecting) {
                m_connectionState = Vpn::ConnectionState::Disconnected;
                emit connectionStateChanged(Vpn::ConnectionState::Disconnected);
            }
            return;
        }
    }
#else
    onConnectionStateChanged(state);
#endif

#ifdef AMNEZIA_DESKTOP
    // «Отключено» во время переподключения — это остановка туннеля самим переподключением; окну оно не нужно,
    // следом придёт «подключено». Но только пока есть что переподключать: если протокола уже нет, «отключено»
    // настоящее, и без него состояние осталось бы «переподключение» навсегда.
    if (state == Vpn::Disconnected && m_connectionState == Vpn::Reconnecting && !m_vpnProtocol.isNull())
        return;
#else
    if (state == Vpn::Disconnected && m_connectionState == Vpn::Reconnecting)
        return;
#endif

#ifdef AMNEZIA_DESKTOP
    if (state != Vpn::ConnectionState::Reconnecting) {
        m_tunnelSuspended = false;   // слой ушёл из «переподключения»: остановка на время проверки больше не в силе
    }
#endif
    m_connectionState = state;
    emit connectionStateChanged(state);
}
