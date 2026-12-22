#include "xrayProtocol.h"

#include "core/protocols/protocolUtils.h"
#include "core/utils/constants/configKeys.h"
#include "core/utils/constants/protocolConstants.h"
#include "core/utils/ipcClient.h"
#include "core/utils/networkUtilities.h"
#include "core/utils/serialization/serialization.h"
#include "core/protocols/xrayAddressPin.h"
#include "ipc.h"

#include <QCryptographicHash>
#include <QHostAddress>
#include <QHostInfo>
#include <QJsonDocument>
#include <QPointer>
#include <QTimer>
#include <QJsonObject>
#include <QNetworkInterface>
#include <QtCore/qlogging.h>
#include <QtCore/qobjectdefs.h>
#include <QtCore/qprocess.h>

#include <exception>

#ifdef Q_OS_MACOS
static const QString tunName = "utun22";
#else
static const QString tunName = "tun2";
#endif

XrayProtocol::XrayProtocol(const QJsonObject &configuration, QObject *parent) : VpnProtocol(configuration, parent)
{
    m_vpnGateway = amnezia::protocols::xray::defaultLocalAddr;
    m_vpnLocalAddress = amnezia::protocols::xray::defaultLocalAddr;
    m_routeGateway = NetworkUtilities::getGatewayAndIface().first;

    m_routeMode = static_cast<amnezia::RouteMode>(configuration.value(amnezia::configKey::splitTunnelType).toInt());
    m_remoteAddress = NetworkUtilities::getIPAddress(m_rawConfig.value(amnezia::configKey::hostName).toString());

    const QString primaryDns = configuration.value(amnezia::configKey::dns1).toString();
    m_dnsServers.push_back(QHostAddress(primaryDns));
    if (primaryDns != amnezia::protocols::dns::amneziaDnsIp) {
        const QString secondaryDns = configuration.value(amnezia::configKey::dns2).toString();
        m_dnsServers.push_back(QHostAddress(secondaryDns));
    }

    QJsonObject xrayConfiguration = configuration.value(ProtocolUtils::key_proto_config_data(Proto::Xray)).toObject();
    if (xrayConfiguration.isEmpty()) {
        xrayConfiguration = configuration.value(ProtocolUtils::key_proto_config_data(Proto::SSXray)).toObject();
    }

    if (xrayConfiguration.isEmpty()) {
        qWarning() << "Xray config wrapper is empty";
        m_xrayConfig = {};
    }

    m_xrayConfig = QJsonDocument::fromJson(xrayConfiguration.value(amnezia::configKey::config).toString().toUtf8()).object();
    if (m_xrayConfig.isEmpty()) {
        qWarning() << "Xray config string is not a valid JSON object";
        m_xrayConfig = {};
    }
}

XrayProtocol::~XrayProtocol()
{
    qDebug() << "XrayProtocol::~XrayProtocol()";
    XrayProtocol::stop();
}

ErrorCode XrayProtocol::start()
{
    qDebug() << "XrayProtocol::start()";

    // Inject SOCKS5 auth into the inbound before starting xray.
    // Re-uses existing credentials if the config already has them (e.g. imported config).
    amnezia::serialization::inbounds::InboundCredentials creds;
    try {
        creds = amnezia::serialization::inbounds::EnsureInboundAuth(m_xrayConfig);
    } catch (const std::exception &e) {
        qCritical() << "EnsureInboundAuth failed:" << e.what();
        return ErrorCode::InternalError;
    }
    m_socksUser = creds.username;
    m_socksPassword = creds.password;
    m_socksPort = creds.port;

    // Адрес подключения в конфиге — имя: подставляем адрес, который приложение разрешило до подъёма туннеля.
    // Иначе ядро разрешало бы имя само уже под туннелем — при DNS вне локальной сети это не удаётся никогда
    // (подробно — xrayAddressPin.h). Имя для TLS и Host остаются именем.
    {
        const QString hostName = m_rawConfig.value(amnezia::configKey::hostName).toString();
        if (!hostName.isEmpty() && !amnezia::xraypin::isIpLiteral(hostName)) {
            QString address = m_remoteAddress;
            if (QHostAddress(address).protocol() != QAbstractSocket::IPv4Protocol) {
                address.clear();
                const QList<QHostAddress> addresses = QHostInfo::fromName(hostName).addresses();
                for (const QHostAddress &candidate : addresses) {
                    if (candidate.protocol() == QAbstractSocket::IPv4Protocol) {
                        address = candidate.toString();
                        break;
                    }
                }
            }
            const int pinned = amnezia::xraypin::pinOutboundAddress(m_xrayConfig, hostName, address);
            if (pinned > 0) {
                qInfo() << "XrayProtocol: the server name in the outbound is replaced by its resolved address";
            } else {
                qWarning() << "XrayProtocol: the server name is not resolved before the tunnel, xray will resolve it itself";
            }
        }
    }

    QString xrayConfigStr = QJsonDocument(m_xrayConfig).toJson(QJsonDocument::Compact);
    if (xrayConfigStr.isEmpty()) {
        qCritical() << "Xray config is empty";
        return ErrorCode::XrayExecutableCrashed;
    }

    // Fix fingerprint: old configs may contain "Mozilla/5.0" which xray-core rejects.
    // Replace with the correct default at runtime so stale stored configs still work.
    if (xrayConfigStr.contains("Mozilla/5.0", Qt::CaseInsensitive)) {
        xrayConfigStr.replace("Mozilla/5.0", amnezia::protocols::xray::defaultFingerprint,
                              Qt::CaseInsensitive);
        qDebug() << "XrayProtocol: patched legacy fingerprint to"
                 << amnezia::protocols::xray::defaultFingerprint;
    }

    // Fix inbound listen address: old configs may use "10.33.0.2" which doesn't exist
    // until TUN is created. xray must listen on 127.0.0.1 so tun2socks can connect.
    if (xrayConfigStr.contains(amnezia::protocols::xray::defaultLocalAddr)) {
        xrayConfigStr.replace(amnezia::protocols::xray::defaultLocalAddr,
                              amnezia::protocols::xray::defaultLocalListenAddr);
        qDebug() << "XrayProtocol: patched legacy inbound listen address to 127.0.0.1";
    }

    // 22.12.2026: каждый вызов службы с ожиданием ответа крутит вложенный цикл событий, и в нём может выполниться
    // отключение: туннель снят, а объект протокола, как правило, тут же удалён. Раньше код после ожидания продолжал
    // подъём — на освобождённой памяти: «Отключить», нажатое во время «Подключение…», роняло приложение с
    // повреждением кучи, а если не роняло, то поднимало туннель и защиту уже после отключения. Теперь после каждого
    // ожидания в start(), startTun2Socks() и setupRouting() проверяется, что объект ещё существует и туннель с тех
    // пор не снимали (m_stopCount); иначе подъём прекращается без ошибки — всё начатое уже снял stop().
    const QPointer<XrayProtocol> self(this);
    const quint64 stopCountAtEntry = m_stopCount;

    return IpcClient::withInterface(
            [&](QSharedPointer<IpcInterfaceReplica> iface) {
                auto xrayStart = iface->xrayStart(xrayConfigStr);
                const bool started = xrayStart.waitForFinished() && xrayStart.returnValue();
                if (self.isNull() || self->m_stopCount != stopCountAtEntry) {
                    return ErrorCode::NoError;   // туннель сняли, пока служба запускала ядро
                }
                if (!started) {
                    qCritical() << "Failed to start xray";
                    return ErrorCode::XrayExecutableCrashed;
                }
                return startTun2Socks();
            },
            []() { return ErrorCode::AmneziaServiceConnectionFailed; });
}

void XrayProtocol::stop()
{
    qDebug() << "XrayProtocol::stop()";

    // 22.12.2026: всё, что начато до этого вызова и сейчас ждёт ответа службы, дальше не продолжается.
    ++m_stopCount;
    // Вызовы службы ниже идут подряд, без проверок между ними. Если эту остановку начал сам протокол (обработчик
    // процесса tun2socks), слой подключения в это время ничем не занят — и новое подключение, начавшись в одном из
    // ожиданий, получило бы свой туннель снятым остатком этих вызовов. Отметка говорит слою, что остановка идёт.
    const StopOnStack stopOnStack;
    // Вызовы службы ниже ждут ответа во вложенном цикле событий. В нём может прийти второе отключение (двойное
    // нажатие «Отключить»): оно снимет туннель само и удалит этот объект — тогда первому здесь делать уже нечего.
    const QPointer<XrayProtocol> self(this);

    IpcClient::withInterface([](QSharedPointer<IpcInterfaceReplica> iface) {
        auto disableKillSwitch = iface->disableKillSwitch();
        if (!disableKillSwitch.waitForFinished() || !disableKillSwitch.returnValue())
            qWarning() << "Failed to disable killswitch";

        auto StartRoutingIpv6 = iface->StartRoutingIpv6();
        if (!StartRoutingIpv6.waitForFinished() || !StartRoutingIpv6.returnValue())
            qWarning() << "Failed to start routing ipv6";

        auto restoreResolvers = iface->restoreResolvers();
        if (!restoreResolvers.waitForFinished() || !restoreResolvers.returnValue())
            qWarning() << "Failed to restore resolvers";

        auto deleteTun = iface->deleteTun(tunName);
        if (!deleteTun.waitForFinished() || !deleteTun.returnValue())
            qWarning() << "Failed to delete tun";

        auto xrayStop = iface->xrayStop();
        if (!xrayStop.waitForFinished() || !xrayStop.returnValue())
            qWarning() << "Failed to stop xray";
    });

    if (self.isNull()) {
        return;
    }

    // Указатель на процесс сбрасываем сразу, а дальше работаем с его копией: с этого мига отложенные обработчики
    // процесса ничего не делают, и повторный вход в stop() не трогает процесс второй раз. Вызовы к процессу и их
    // порядок прежние.
    if (const QSharedPointer<IpcProcessInterfaceReplica> process = m_tun2socksProcess) {
        m_tun2socksProcess.reset();
        process->blockSignals(true);

#ifndef Q_OS_WIN
        process->terminate();
        auto waitForFinished = process->waitForFinished(1000);
        if (!waitForFinished.waitForFinished() || !waitForFinished.returnValue()) {
            qWarning() << "Failed to terminate tun2socks. Killing the process...";
            process->kill();
        }
#else
        // terminate does not do anything useful on Windows
        // so just kill the process
        process->kill();
#endif

        process->close();
    }

    if (self.isNull()) {
        return;   // объект удалён, пока ждали завершения процесса
    }
    setConnectionState(Vpn::ConnectionState::Disconnected);
}

ErrorCode XrayProtocol::startTun2Socks()
{
    // 22.12.2026: туннель могут снять, пока служба создаёт процесс (см. пояснение в start()).
    const QPointer<XrayProtocol> self(this);
    const quint64 stopCountAtEntry = m_stopCount;
    const auto stopped = [&self, stopCountAtEntry]() { return self.isNull() || self->m_stopCount != stopCountAtEntry; };

    // Реплику процесса сначала получаем в локальную переменную: если туннель за это время сняли, записывать её уже
    // некуда, и процесс не запускается.
    const QSharedPointer<IpcProcessInterfaceReplica> createdProcess = IpcClient::CreatePrivilegedProcess();
    if (stopped()) {
        return ErrorCode::NoError;
    }
    // Если служба не ответила, реплики процесса нет вовсе — раньше следующая строка в таком случае обращалась по
    // пустому указателю.
    if (!createdProcess || !createdProcess->waitForSource()) {
        return stopped() ? ErrorCode::NoError : ErrorCode::AmneziaServiceConnectionFailed;
    }
    if (stopped()) {
        return ErrorCode::NoError;
    }
    m_tun2socksProcess = createdProcess;

    const QString proxyUrl = QString("socks5://%1:%2@127.0.0.1:%3").arg(m_socksUser, m_socksPassword, QString::number(m_socksPort));

    m_tun2socksProcess->setProgram(PermittedProcess::Tun2Socks);
    m_tun2socksProcess->setArguments({ "-device", QString("tun://%1").arg(tunName), "-proxy", proxyUrl });

    // 22.12.2026: обработчики ниже вызываются отложенно, через очередь событий, и сами ждут ответов службы, а каждое
    // такое ожидание крутит вложенный цикл событий. Поэтому и к началу обработчика, и после любого ожидания в нём
    // процесс, для которого обработчик подключён, может быть уже снят: stop() сбрасывает m_tun2socksProcess, а
    // событие, которое уже стояло в очереди, всё равно доставляется (blockSignals останавливает только новые
    // сигналы) — в ближайшем вложенном цикле, например пока слой подключения после stop() ждёт ответа службы.
    // Раньше обработчик вывода в таком случае обращался к реплике по пустому указателю: приложение падало при
    // отключении, если tun2socks что-то написал в последние мгновения перед остановкой. Теперь обработчик, чей
    // процесс больше не текущий (снят либо заменён новым запуском), ничего не делает. Объекта протокола после
    // ожидания тоже может уже не быть — это проверяется первым. Туннель считается снятым с первой строки stop()
    // (m_stopCount), а не с момента сброса указателя: иначе обработчик, вклинившийся в ожидания самого stop(),
    // успевал бы настроить маршруты и защиту прямо во время снятия, и они оставались бы после отключения.
    const QWeakPointer<IpcProcessInterfaceReplica> startedProcess = m_tun2socksProcess;
    const quint64 stopCountAtStart = m_stopCount;

    connect(
            m_tun2socksProcess.data(), &IpcProcessInterfaceReplica::readyReadStandardError, this, 
            [this, startedProcess, stopCountAtStart]() {
                const QSharedPointer<IpcProcessInterfaceReplica> process = startedProcess.toStrongRef();
                if (!process || process != m_tun2socksProcess || m_stopCount != stopCountAtStart) {
                    return;
                }
                const QPointer<XrayProtocol> self(this);
                const auto stale = [&self, &process, stopCountAtStart]() {
                    return self.isNull() || process != self->m_tun2socksProcess || self->m_stopCount != stopCountAtStart;
                };

                auto readAllStandardError = process->readAllStandardError();
                if (!readAllStandardError.waitForFinished()) {
                    qWarning() << "Failed to read output from tun2socks";
                    return;
                }
                if (stale()) {
                    return;   // пока ждали ответа службы, туннель сняли
                }

                const QString line = readAllStandardError.returnValue();

                if (!line.contains("[TCP]") && !line.contains("[UDP]"))
                    qDebug() << "[tun2socks]:" << line;

                if (line.contains("[STACK] tun://") && line.contains("<-> socks5://")) {
                    disconnect(process.data(), &IpcProcessInterfaceReplica::readyReadStandardOutput, this, nullptr);

                    const ErrorCode res = setupRouting();
                    if (stale()) {
                        return;   // пока настраивались маршруты, туннель сняли: ни «подключено», ни ошибки уже не нужно
                    }
                    if (res != ErrorCode::NoError) {
                        stop();
                        if (self.isNull()) {
                            return;   // пока снимали туннель после ошибки, объект удалили (нажали «Отключить»)
                        }
                        setLastError(res);
                    } else {
                        setConnectionState(Vpn::ConnectionState::Connected);
                    }
                }
            },
            Qt::QueuedConnection);

    connect(
            m_tun2socksProcess.data(), &IpcProcessInterfaceReplica::finished, this,
            [this, startedProcess, stopCountAtStart](int exitCode, QProcess::ExitStatus exitStatus) {
                // 22.12.2026: процесс уже снят stop() либо заменён новым запуском — это не сбой, сообщать не о чем.
                // Раньше при снятом процессе обработчик шёл дальше: повторный stop() и ошибка после обычного отключения.
                const QSharedPointer<IpcProcessInterfaceReplica> process = startedProcess.toStrongRef();
                if (!process || process != m_tun2socksProcess || m_stopCount != stopCountAtStart) {
                    return;
                }
                const QPointer<XrayProtocol> self(this);

                // Check stdout for "resource busy" — the TUN device was not yet released
                // by the previous tun2socks instance. Retry after a short delay.
                bool resourceBusy = false;
                auto readOut = process->readAllStandardOutput();
                if (readOut.waitForFinished()) {
                    resourceBusy = readOut.returnValue().contains("resource busy");
                }
                if (self.isNull() || process != self->m_tun2socksProcess || self->m_stopCount != stopCountAtStart) {
                    return;   // пока ждали ответа службы, туннель сняли
                }

                if (resourceBusy && m_tun2socksRetryCount < maxTun2SocksRetries) {
                    m_tun2socksRetryCount++;
                    qWarning() << QString("Tun2socks: TUN resource busy, retrying (%1/%2) in %3ms...")
                                      .arg(m_tun2socksRetryCount)
                                      .arg(maxTun2SocksRetries)
                                      .arg(tun2socksRetryDelayMs);
                    QTimer::singleShot(tun2socksRetryDelayMs, this, [this, startedProcess, stopCountAtStart]() {
                        // За паузу туннель могли снять или поднять заново — тогда повторять нечего.
                        const QSharedPointer<IpcProcessInterfaceReplica> finishedProcess = startedProcess.toStrongRef();
                        if (!finishedProcess || finishedProcess != m_tun2socksProcess || m_stopCount != stopCountAtStart) {
                            return;
                        }
                        const QPointer<XrayProtocol> self(this);
                        if (ErrorCode err = startTun2Socks(); err != ErrorCode::NoError) {
                            stop();
                            if (self.isNull()) {
                                return;
                            }
                            setLastError(err);
                        }
                    });
                    return;
                }

                m_tun2socksRetryCount = 0;

                if (exitStatus == QProcess::ExitStatus::CrashExit) {
                    qCritical() << "Tun2socks process crashed!";
                } else {
                    qCritical() << QString("Tun2socks process was closed with %1 exit code").arg(exitCode);
                }
                stop();
                if (self.isNull()) {
                    return;
                }
                setLastError(ErrorCode::Tun2SockExecutableCrashed);
            },
            Qt::QueuedConnection);

    m_tun2socksProcess->start();
    return ErrorCode::NoError;
}

ErrorCode XrayProtocol::setupRouting()
{
    // 22.12.2026: туннель могут снять и посреди настройки (см. пояснение в start()). Тогда следующие шаги — TUN,
    // DNS, защита от утечек, маршруты, IPv6 — делать нельзя: они остались бы включёнными после отключения. Что
    // успело выполниться раньше, уже снял stop(). Возвращаемое значение в этом случае вызывающему не нужно: он сам
    // проверяет, что туннель сняли.
    const QPointer<XrayProtocol> self(this);
    const quint64 stopCountAtEntry = m_stopCount;

    return IpcClient::withInterface(
            [this, self, stopCountAtEntry](QSharedPointer<IpcInterfaceReplica> iface) -> ErrorCode {
                const auto stopped = [&self, stopCountAtEntry]() { return self.isNull() || self->m_stopCount != stopCountAtEntry; };
#ifdef Q_OS_WIN
                const int inetAdapterIndex = NetworkUtilities::AdapterIndexTo(QHostAddress(m_remoteAddress));
#endif
                auto createTun = iface->createTun(tunName, amnezia::protocols::xray::defaultLocalAddr);
                if (!createTun.waitForFinished() || !createTun.returnValue()) {
                    qCritical() << "Failed to assign IP address for TUN";
                    return ErrorCode::InternalError;
                }
                if (stopped()) {
                    return ErrorCode::InternalError;
                }

                auto updateResolvers = iface->updateResolvers(tunName, m_dnsServers);
                if (!updateResolvers.waitForFinished() || !updateResolvers.returnValue()) {
                    qCritical() << "Failed to set DNS resolvers for TUN";
                    return ErrorCode::InternalError;
                }
                if (stopped()) {
                    return ErrorCode::InternalError;
                }

#ifdef Q_OS_WIN
                int vpnAdapterIndex = -1;
                QList<QNetworkInterface> netInterfaces = QNetworkInterface::allInterfaces();
                for (auto &netInterface : netInterfaces) {
                    for (auto &address : netInterface.addressEntries()) {
                        if (m_vpnLocalAddress == address.ip().toString())
                            vpnAdapterIndex = netInterface.index();
                    }
                }
#else
                static const int vpnAdapterIndex = 0;
#endif
                const bool killSwitchEnabled = QVariant(m_rawConfig.value(configKey::killSwitchOption).toString()).toBool();
                if (killSwitchEnabled) {
                    if (vpnAdapterIndex != -1) {
                        QJsonObject config = m_rawConfig;
                        config.insert("vpnServer", m_remoteAddress);

                        // 22.12.2026: iface — та же реплика службы, уже проверенная. Повторный запрос реплики
                        // (IpcClient::Interface()) при задержке службы возвращает пустой указатель, и обращение по
                        // нему было бы падением.
                        auto enableKillSwitch = iface->enableKillSwitch(config, vpnAdapterIndex);
                        if (!enableKillSwitch.waitForFinished() || !enableKillSwitch.returnValue()) {
                            qCritical() << "Failed to enable killswitch";
                            return ErrorCode::InternalError;
                        }
                        if (stopped()) {
                            return ErrorCode::InternalError;
                        }
                    } else
                        qWarning() << "Failed to get vpnAdapterIndex. Killswitch disabled";
                }

                if (m_routeMode == amnezia::RouteMode::VpnAllSites) {
                    static const QStringList subnets = { "1.0.0.0/8",  "2.0.0.0/7",  "4.0.0.0/6",  "8.0.0.0/5",
                                                         "16.0.0.0/4", "32.0.0.0/3", "64.0.0.0/2", "128.0.0.0/1" };

                    auto routeAddList = iface->routeAddList(m_vpnGateway, subnets);
                    if (!routeAddList.waitForFinished() || routeAddList.returnValue() != subnets.count()) {
                        qCritical() << "Failed to set routes for TUN";
                        return ErrorCode::InternalError;
                    }
                    if (stopped()) {
                        return ErrorCode::InternalError;
                    }
                }

                auto StopRoutingIpv6 = iface->StopRoutingIpv6();
                if (!StopRoutingIpv6.waitForFinished() || !StopRoutingIpv6.returnValue()) {
                    qCritical() << "Failed to disable IPv6 routing";
                    return ErrorCode::InternalError;
                }
                if (stopped()) {
                    return ErrorCode::InternalError;
                }

#ifdef Q_OS_WIN
                if (inetAdapterIndex != -1 && vpnAdapterIndex != -1) {
                    QJsonObject config = m_rawConfig;
                    config.insert("inetAdapterIndex", inetAdapterIndex);
                    config.insert("vpnAdapterIndex", vpnAdapterIndex);
                    config.insert("vpnGateway", m_vpnGateway);
                    config.insert("vpnServer", m_remoteAddress);

                    auto enablePeerTraffic = iface->enablePeerTraffic(config);
                    if (!enablePeerTraffic.waitForFinished() || !enablePeerTraffic.returnValue()) {
                        qCritical() << "Failed to enable peer traffic";
                        return ErrorCode::InternalError;
                    }
                } else
                    qWarning() << "Failed to get adapter indexes. Split-tunneling disabled";
#endif
                return ErrorCode::NoError;
            },
            []() { return ErrorCode::AmneziaServiceConnectionFailed; });
}
