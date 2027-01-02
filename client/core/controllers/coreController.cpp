#include "coreController.h"

#include <QDirIterator>
#include <QHostAddress>
#include <QNetworkInterface>
#include <QOperatingSystemVersion>
#include <QTranslator>
#include <QTimer>

#include "core/utils/selfhosted/sshSession.h"
#include "core/controllers/selfhosted/installController.h"
#include "core/controllers/selfhosted/importController.h"
#include "core/controllers/coreSignalHandlers.h"
#include "core/controllers/servicePathHandover.h"
#include "core/utils/constants/protocolConstants.h"
#include "logger.h"
#include "secureQSettings.h"
#if defined(Q_OS_WIN) && defined(AMNEZIA_DESKTOP)
    #include "core/utils/networkUtilities.h"   // есть ли сеть со шлюзом, кроме туннеля (срок рукопожатия AmneziaWG)
#endif

#if defined(Q_OS_ANDROID)
    #include "core/utils/installedAppsImageProvider.h"
    #include "platforms/android/android_controller.h"
#endif

#if defined(Q_OS_IOS)
    #include "platforms/ios/ios_controller.h"
    #include <NvoVPN-Swift.h>
#elif defined(MACOS_NE)
    #include "platforms/ios/ios_controller.h"   // 01.10.2026 (аудит D-15): подсказка про одобрение сетевого расширения
#endif

namespace {
    // Сколько ждать после разрыва мёртвого awg-туннеля, прежде чем идти на бэкенд за VLESS-конфигом.
    // Замер на macOS: система возвращает дефолтный маршрут с utun на физический интерфейс за <1 сек.
    constexpr int kStealthRouteRestoreMs = 1200;
    // 21.12.2026: об одной неудаче пути движок может сообщить дважды подряд (состояние Error от протокола и от слоя
    // подключения). Второй сигнал в пределах этого срока — отголосок первого, а не ошибка следующего пути: тот
    // поднимается только через kStealthRouteRestoreMs.
    constexpr int kPathErrorEchoMs = 600;

    // Детектор «мёртвого туннеля»: пауза после «Подключено» перед активной пробой живости.
    constexpr int kTunnelProbeDelayMs = 2500;

#if defined(Q_OS_ANDROID)
    // 28.12.2026, Android: сколько ждать рукопожатия AmneziaWG, если сервер не подсказал срок (awg_watchdog_ms).
    // Первое рукопожатие служба замечает за 0,2–1,5 с; если оно потерялось, протокол повторяет его через 5,0–5,33 с,
    // и ответ виден к 5,4–7,5 с от начала подключения в службе. Прежние 3 с повторной попытки не дожидались вовсе:
    // рабочий туннель снимался, и приложение уходило на VLESS.
    constexpr int kAndroidAwgWatchdogMs = 8000;
#endif

    // Сколько нод подряд можно молча сменить в «Авто», если туннель встаёт мёртвым, и через сколько
    // счётчик забывается (сеть у человека могла измениться — новая попытка должна получить свои две).
    constexpr int kDeadTunnelMaxRetries = 2;
    constexpr int kDeadTunnelForgetSec = 300;

    // 12.12.2026, сторож живости посреди сессии (SessionSentinel).
    // Тот же путь после его смерти поднимаем заново не чаще раза в это время: умер снова раньше — уходим на запасной.
    constexpr int kSameRaiseMemorySec = 600;
    // Проверку обычной сетью начинаем, когда туннель действительно снят: ждём этого состояния не дольше
    // kTeardownWaitMaxMs, опрашивая раз в kTeardownPollMs, и даём маршруту kTeardownSettleMs на возврат.
    constexpr int kTeardownPollMs = 300;
    constexpr int kTeardownWaitMaxMs = 10000;
    constexpr int kTeardownSettleMs = 800;

    // Есть ли у устройства поднятый сетевой интерфейс с адресом, кроме петли и самого туннеля xray (его адрес известен).
    // Нет ни одного — сети нет вовсе (Wi-Fi выключен, кабель вынут, сон): в таком случае туннель не трогаем.
    // Посторонние виртуальные интерфейсы (гипервизоры, контейнеры) считаются «сетью»: тогда связь проверит проба
    // обычной сетью — это лишний шаг, но не ошибка.
    bool deviceHasNetworkLink()
    {
        const QHostAddress tunAddress(QString::fromLatin1(amnezia::protocols::xray::defaultLocalAddr));
        const QList<QNetworkInterface> interfaces = QNetworkInterface::allInterfaces();
        for (const QNetworkInterface &iface : interfaces) {
            const QNetworkInterface::InterfaceFlags flags = iface.flags();
            if (!flags.testFlag(QNetworkInterface::IsUp) || !flags.testFlag(QNetworkInterface::IsRunning)
                    || flags.testFlag(QNetworkInterface::IsLoopBack)) {
                continue;
            }
            bool isTunnel = false;
            bool hasAddress = false;
            const QList<QNetworkAddressEntry> entries = iface.addressEntries();
            for (const QNetworkAddressEntry &entry : entries) {
                const QHostAddress ip = entry.ip();
                if (ip == tunAddress) {
                    isTunnel = true;
                    break;
                }
                if (!ip.isLoopback() && !ip.isLinkLocal()) {
                    hasAddress = true;
                }
            }
            if (!isTunnel && hasAddress) {
                return true;
            }
        }
        return false;
    }

#ifdef AMNEZIA_DESKTOP
    // То же для туннеля AmneziaWG: есть ли у устройства сеть, кроме самого туннеля. Интерфейс туннеля узнаём по
    // имени — служба создаёт его под постоянным именем («NvoVPN» на Windows, WireguardUtilsWindows::s_interfaceName();
    // «amn0» на остальных, WG_INTERFACE) — и по адресу из ответа сервера, если он известен.
    bool deviceHasNetworkBesidesAwgTunnel(const QString &tunnelIp)
    {
        const QHostAddress tunnelAddress(tunnelIp);
#ifdef Q_OS_WIN
        // На Windows «сетью» считается только адаптер со шлюзом. Виртуальные адаптеры гипервизоров (Hyper-V, WSL,
        // VirtualBox, VMware) подняты всегда и имеют адрес: по ним сеть «была бы» и сразу после пробуждения, когда
        // настоящей сети ещё нет, — срок вышел бы зря, а запрос к серверу за запасным протоколом не прошёл бы.
        // Имя адаптера туннеля AmneziaWG задаёт служба: WireguardUtilsWindows::s_interfaceName().
        return NetworkUtilities::hasGatewayOutsideTunnel(QStringLiteral("NvoVPN"), tunnelAddress);
#else
        const QList<QNetworkInterface> interfaces = QNetworkInterface::allInterfaces();
        for (const QNetworkInterface &iface : interfaces) {
            const QNetworkInterface::InterfaceFlags flags = iface.flags();
            if (!flags.testFlag(QNetworkInterface::IsUp) || !flags.testFlag(QNetworkInterface::IsRunning)
                    || flags.testFlag(QNetworkInterface::IsLoopBack)) {
                continue;
            }
            if (iface.humanReadableName().contains(QLatin1String("AmneziaVPN")) || iface.name() == QLatin1String("amn0")) {
                continue;
            }
            bool isTunnel = false;
            bool hasAddress = false;
            const QList<QNetworkAddressEntry> entries = iface.addressEntries();
            for (const QNetworkAddressEntry &entry : entries) {
                const QHostAddress ip = entry.ip();
                if (!tunnelAddress.isNull() && ip == tunnelAddress) {
                    isTunnel = true;
                    break;
                }
                if (!ip.isLoopback() && !ip.isLinkLocal()) {
                    hasAddress = true;
                }
            }
            if (!isTunnel && hasAddress) {
                return true;
            }
        }
        return false;
#endif
    }
#endif
}

CoreController::CoreController(const QSharedPointer<VpnConnection> &vpnConnection, SecureQSettings* settings,
                               QQmlApplicationEngine *engine, QObject *parent)
    : QObject(parent), m_vpnConnection(vpnConnection), m_settings(settings), m_engine(engine)
{
    initRepositories();
    initCoreControllers();
    initModels();
    initControllers();
    initSignalHandlers();

    initAndroidController();
    initAppleController();
    initLogging();

    m_translator = new QTranslator(this);
    if (m_appSettingsRepository) {
        updateTranslator(m_appSettingsRepository->getAppLanguage());
    }
}

void CoreController::setQmlContextProperty(const QString &name, QObject *value)
{
    if (m_engine) {
        m_engine->rootContext()->setContextProperty(name, value);
    }
}

void CoreController::initModels()
{
    m_containersModel = new ContainersModel(this);
    setQmlContextProperty("ContainersModel", m_containersModel);

    m_defaultServerContainersModel = new ContainersModel(this);
    setQmlContextProperty("DefaultServerContainersModel", m_defaultServerContainersModel);

    m_serversModel = new ServersModel(this);
    setQmlContextProperty("ServersModel", m_serversModel);

    m_languageModel = new LanguageModel(this);
    setQmlContextProperty("LanguageModel", m_languageModel);

    m_ipSplitTunnelingModel = new IpSplitTunnelingModel(this);
    setQmlContextProperty("IpSplitTunnelingModel", m_ipSplitTunnelingModel);

    m_allowedDnsModel = new AllowedDnsModel(this);
    setQmlContextProperty("AllowedDnsModel", m_allowedDnsModel);

    m_appSplitTunnelingModel = new AppSplitTunnelingModel(this);
    setQmlContextProperty("AppSplitTunnelingModel", m_appSplitTunnelingModel);

    m_protocolsModel = new ProtocolsModel(this);
    setQmlContextProperty("ProtocolsModel", m_protocolsModel);

    m_openVpnConfigModel = new OpenVpnConfigModel(this);
    setQmlContextProperty("OpenVpnConfigModel", m_openVpnConfigModel);

    m_wireGuardConfigModel = new WireGuardConfigModel(this);
    setQmlContextProperty("WireGuardConfigModel", m_wireGuardConfigModel);

    m_awgConfigModel = new AwgConfigModel(this);
    setQmlContextProperty("AwgConfigModel", m_awgConfigModel);

    m_xrayConfigModel = new XrayConfigModel(this);
    setQmlContextProperty("XrayConfigModel", m_xrayConfigModel);

    m_xrayConfigSnapshotsModel = new XrayConfigSnapshotsModel(m_appSettingsRepository, m_xrayConfigModel, this);
    setQmlContextProperty("XrayConfigSnapshotsModel", m_xrayConfigSnapshotsModel);

    m_torConfigModel = new TorConfigModel(this);
    setQmlContextProperty("TorConfigModel", m_torConfigModel);

#ifdef Q_OS_WINDOWS
    m_ikev2ConfigModel = new Ikev2ConfigModel(this);
    setQmlContextProperty("Ikev2ConfigModel", m_ikev2ConfigModel);
#endif

    m_sftpConfigModel = new SftpConfigModel(this);
    setQmlContextProperty("SftpConfigModel", m_sftpConfigModel);

    m_socks5ConfigModel = new Socks5ProxyConfigModel(this);
    setQmlContextProperty("Socks5ProxyConfigModel", m_socks5ConfigModel);

    m_mtProxyConfigModel = new MtProxyConfigModel(this);
    setQmlContextProperty("MtProxyConfigModel", m_mtProxyConfigModel);

    m_telemtConfigModel = new TelemtConfigModel(this);
    setQmlContextProperty("TelemtConfigModel", m_telemtConfigModel);

    m_clientManagementModel = new ClientManagementModel(this);
    setQmlContextProperty("ClientManagementModel", m_clientManagementModel);

    m_apiServicesModel = new ApiServicesModel(this);
    setQmlContextProperty("ApiServicesModel", m_apiServicesModel);

    m_apiCountryModel = new ApiCountryModel(this);
    setQmlContextProperty("ApiCountryModel", m_apiCountryModel);

    m_apiSubscriptionPlansModel = new ApiSubscriptionPlansModel(this);
    setQmlContextProperty("ApiSubscriptionPlansModel", m_apiSubscriptionPlansModel);

    m_apiBenefitsModel = new ApiBenefitsModel(this);
    setQmlContextProperty("ApiBenefitsModel", m_apiBenefitsModel);

    m_apiAccountInfoModel = new ApiAccountInfoModel(this);
    setQmlContextProperty("ApiAccountInfoModel", m_apiAccountInfoModel);

    m_apiDevicesModel = new ApiDevicesModel(this);
    setQmlContextProperty("ApiDevicesModel", m_apiDevicesModel);

    m_nvoServersModel = new NvoServersModel(this);
    setQmlContextProperty("NvoServersModel", m_nvoServersModel);

    m_newsModel = new NewsModel(m_appSettingsRepository, this);
    setQmlContextProperty("NewsModel", m_newsModel);
}

void CoreController::initRepositories()
{
    m_serversRepository = new SecureServersRepository(m_settings, this);
    m_appSettingsRepository = new SecureAppSettingsRepository(m_settings, this);

    if (m_vpnConnection) {
        m_vpnConnection->setRepositories(m_serversRepository, m_appSettingsRepository);
    }
}

void CoreController::initCoreControllers()
{
    m_serversController = new ServersController(m_serversRepository, m_appSettingsRepository, this);
    m_appSplitTunnelingController = new AppSplitTunnelingController(m_appSettingsRepository);
    m_usersController = new UsersController(m_serversRepository, this);
    m_ipSplitTunnelingController = new IpSplitTunnelingController(m_appSettingsRepository, this);
    m_allowedDnsController = new AllowedDnsController(m_appSettingsRepository);
    m_servicesCatalogController = new ServicesCatalogController(m_appSettingsRepository);
    m_subscriptionController = new SubscriptionController(m_serversRepository, m_appSettingsRepository);
    m_newsController = new NewsController(m_appSettingsRepository, m_serversRepository);
    m_updateController = new UpdateController(m_appSettingsRepository, this);
    
    m_installController = new InstallController(m_serversRepository, m_appSettingsRepository, this);
    m_exportController = new ExportController(m_serversRepository, m_appSettingsRepository, this);
    m_importCoreController = new ImportController(m_serversRepository, m_appSettingsRepository, this);
    m_connectionController = new ConnectionController(m_serversRepository, m_appSettingsRepository, m_vpnConnection.get(), this);
    m_settingsController = new SettingsController(m_serversRepository, m_appSettingsRepository, this);
}

void CoreController::initControllers()
{
    m_connectionUiController = new ConnectionUiController(m_connectionController, m_serversController, this);
    setQmlContextProperty("ConnectionController", m_connectionUiController);

    if (m_engine) {
        m_focusController = new FocusController(m_engine, this);
        setQmlContextProperty("FocusController", m_focusController);
    }

    m_installUiController = new InstallUiController(m_installController, m_serversController, m_settingsController, m_protocolsModel, m_usersController,
                                                     m_awgConfigModel, m_wireGuardConfigModel, m_openVpnConfigModel, m_xrayConfigModel, m_torConfigModel,
#ifdef Q_OS_WINDOWS
                                                     m_ikev2ConfigModel,
#endif
                                                     m_sftpConfigModel, m_socks5ConfigModel, m_mtProxyConfigModel, m_telemtConfigModel,
                                                     m_connectionController, this);
    setQmlContextProperty("InstallController", m_installUiController);

    m_importController = new ImportUiController(m_importCoreController, this);
    setQmlContextProperty("ImportController", m_importController);

    m_exportUiController = new ExportUiController(m_exportController, this);
    setQmlContextProperty("ExportController", m_exportUiController);

    m_languageUiController = new LanguageUiController(m_settingsController, m_languageModel, this);
    setQmlContextProperty("LanguageUiController", m_languageUiController);

    m_settingsUiController = new SettingsUiController(m_settingsController, m_serversController, this);
    setQmlContextProperty("SettingsController", m_settingsUiController);

    m_pageController = new PageController(m_serversController, m_settingsController, this);
    setQmlContextProperty("PageController", m_pageController);

    m_serversUiController = new ServersUiController(m_serversController, m_settingsController, m_serversModel, m_containersModel, m_defaultServerContainersModel, this);
    setQmlContextProperty("ServersUiController", m_serversUiController);

    m_ipSplitTunnelingUiController = new IpSplitTunnelingUiController(m_ipSplitTunnelingController, m_ipSplitTunnelingModel, this);
    setQmlContextProperty("IpSplitTunnelingController", m_ipSplitTunnelingUiController);

    m_allowedDnsUiController = new AllowedDnsUiController(m_allowedDnsController, m_allowedDnsModel, this);
    setQmlContextProperty("AllowedDnsController", m_allowedDnsUiController);

    m_appSplitTunnelingUiController = new AppSplitTunnelingUiController(m_appSplitTunnelingController, m_appSplitTunnelingModel, this);
    setQmlContextProperty("AppSplitTunnelingController", m_appSplitTunnelingUiController);

    m_systemController = new SystemController(this);
    setQmlContextProperty("SystemController", m_systemController);

    m_networkReachabilityController = new NetworkReachabilityController(this);
    setQmlContextProperty("NetworkReachabilityController", m_networkReachabilityController);
    setQmlContextProperty("NetworkReachability", m_networkReachabilityController);

    m_servicesCatalogUiController = new ServicesCatalogUiController(m_servicesCatalogController, m_apiServicesModel, this);
    setQmlContextProperty("ServicesCatalogUiController", m_servicesCatalogUiController);

    m_subscriptionUiController = new SubscriptionUiController(m_serversController, m_apiServicesModel, m_servicesCatalogController, m_subscriptionController,
                                                              m_apiSubscriptionPlansModel, m_apiBenefitsModel, m_apiAccountInfoModel,
                                                              m_apiCountryModel, m_apiDevicesModel, m_settingsController,
                                                              m_connectionController, this);
    setQmlContextProperty("SubscriptionUiController", m_subscriptionUiController);

    m_apiNewsUiController = new ApiNewsUiController(m_newsModel, m_newsController, this);
    setQmlContextProperty("ApiNewsController", m_apiNewsUiController);

    m_updateUiController = new UpdateUiController(m_updateController, this);
    setQmlContextProperty("UpdateController", m_updateUiController);

    // NvoVPN: свой API-клиент (логин/серверы/конфиг/подписка). Доступен в QML как `NvoApi`.
    m_nvoApiController = new NvoApiController(m_settings, m_nvoServersModel, this);
    setQmlContextProperty("NvoApi", m_nvoApiController);

    // Маскировка (VLESS-фолбек): watchdog handshake AWG. Штатный AmneziaWG-handshake проходит за 1-2 сек;
    // если за 3 сек нет перехода в Connected (DPI режет UDP) — тихо пробуем VLESS того же сервера.
    // 3 сек (не 5): рабочий awg встаёт за 1-2 сек, а у большинства RF он вообще не встаёт (DPI) — нет смысла
    // ждать дольше. Не стартует для не-AWG и в режиме «выкл»; гасится при первом же успешном/ошибочном
    // исходе — то есть на рабочем AWG ведёт себя ровно как раньше.
    m_stealthWatchdog = new QTimer(this);
    m_stealthWatchdog->setSingleShot(true);
    // 29.12.2026: исход перебора путей, отданного службе Android. Ни один путь не поднялся либо в «Авто» вышел срок —
    // окно продолжает так же, как раньше поступало сразу: другой сервер в «Авто», ошибка при выбранной стране.
    m_servicePathHandover = new ServicePathHandover(this);
    connect(m_servicePathHandover, &ServicePathHandover::pathsExhausted, this, [this](bool tunnelDown) {
        // Дальше туннель снова ведёт окно: снятие туннеля и новая попытка — не обрыв рабочего AmneziaWG и не
        // перебор службы.
        m_awgTunnelWasUp = false;
        m_nvoApiController->noteProtoSwitchFailed();
        if (!tunnelDown) {
            continueDeadTunnelOnAnotherServer(false);   // сама снимет туннель и выждет возврат маршрута
            return;
        }
        // Туннель только что сняла служба. Выжидаем возврат маршрута так же, как после снятия туннеля самим окном:
        // запрос за другим сервером идёт обычной сетью. Проверка поколения — как там же: за паузу человек мог
        // подключиться сам, отключиться или выйти из аккаунта.
        const int gen = m_nvoApiController->connectGeneration();
        QTimer::singleShot(kStealthRouteRestoreMs, this, [this, gen]() {
            if (gen == m_nvoApiController->connectGeneration()) {
                continueDeadTunnelOnAnotherServer(true);
            }
        });
    });
#if defined(Q_OS_IOS)
    // 16.09.2026 (тикет TKT-1789577343788): расширение iOS поднимается 5–8 с, а при первом подключении ещё и ждёт
    // системный диалог «Добавить VPN». 3 с рвали уже встающий туннель (рукопожатие было, трафик шёл) и уводили на
    // VLESS. На iOS ждём 15 с; старым сборкам сервер помечает awg-ответ «wireguard», чтобы сторож не запускался вовсе.
    m_stealthWatchdog->setInterval(15000);
#else
    m_stealthWatchdog->setInterval(3000);
#endif
    connect(m_stealthWatchdog, &QTimer::timeout, this, [this]() {
        // Страховка от гонки: фолбечим только если за таймаут так и не подключились.
        if (!m_connectionUiController->isConnected()) {
            startStealthFallback();
        }
    });
#ifdef AMNEZIA_DESKTOP
    // 22.12.2026: срок на рукопожатие AmneziaWG при переподключении. Сторож выше взводится только при новом
    // подключении через сервер; переподключение после сна или смены сети слой подключения делает сам, и без срока
    // оно ждало бы вечно, если рукопожатие так и не пришло. Автомат и его описание — ReconnectHandshakeWatch.
    initReconnectWatch();
#endif
    // Успех — снимаем watchdog. Явный сбой AWG (Error/Disconnected) ДО таймаута — не ждём 5с,
    // фолбечим на VLESS сразу. Watchdog активен только на awg-попытке в stealthMode=1, поэтому
    // isActive() гарантирует, что это именно неудавшийся awg-коннект (не ручной дисконнект/дроп сессии).
    connect(m_connectionUiController, &ConnectionUiController::connectionStateChanged, this, [this]() {
        // 21.12.2026: базу API приложение выбирает только по прямой сети — контроллеру нужно знать, поднят ли
        // туннель. Сообщаем при любой смене состояния, до всех ранних выходов ниже.
        m_nvoApiController->noteTunnelState(m_connectionUiController->isConnected());
#ifdef AMNEZIA_DESKTOP
        // Срок на рукопожатие при переподключении AmneziaWG: автомат узнаёт о каждой смене состояния слоя.
        feedReconnectWatch();
#endif
        // Мы сами рвём туннель перед фолбеком — приходящие от разрыва состояния игнорируем,
        // запрос за VLESS уйдёт по таймеру из startStealthFallback(), когда вернётся маршрут.
        if (m_stealthFallbackPending) {
            return;
        }
        // §5.7 (Android): служба сама переключает путь при обрыве (PROTO_SWITCHING…PROTO_SWITCHED) —
        // её разрыв/подъём не наш обрыв и не повод для второго фолбека.
        if (m_nvoApiController->serviceSwitching()) {
            return;
        }
        if (!m_connectionUiController->isConnected() && !m_connectionUiController->isConnectionInProgress()) {
            // Туннеля больше нет (отключение, ошибка): сторожить нечего. Снятие туннеля самим сторожем сюда не
            // доходит — на это время стоит m_stealthFallbackPending. «Переподключение» после смены сети или сна
            // тоже не доходит: оно идёт как подключение в процессе.
            m_sessionSentinel->disarm();
            // Android: туннель пропал, а служба пути не перебирает (иначе мы вышли бы выше) — значит, сообщение
            // окна о мёртвом туннеле она не приняла: туннель в тот же миг снят по другой причине. Ждать исхода
            // перебора нечего; без этого срок «Авто» через 30 секунд поднял бы VPN у человека, который отключён.
            m_servicePathHandover->cancel();
        }
        if (m_connectionUiController->isConnected()) {
            stopAwgWatch();
            m_nvoApiController->clearAutoConnectFlag();   // успешно подключились — «авто-старт» больше не в силе
            m_nvoApiController->notifyConnected();        // awg встал → снять «память» провала (снова awg-first)
            m_nvoApiController->reportTunnelUp();         // 11.12.2026: время подъёма для события tunnel_up (уйдёт после пробы)
            // Запоминаем, что живой awg-туннель БЫЛ: если он оборвётся сам, это повод уйти на VLESS.
            m_awgTunnelWasUp = (m_nvoApiController->lastProtocol() == QStringLiteral("amneziawg"));
            // Android: живость посреди сессии и перерейс awg→VLESS(direct)→VLESS(CDN) целиком в СЛУЖБЕ
            // (§5.7, AmneziaVpnService) — она жива и в фоне, где Qt/C++ спит. Здесь ничего не сторожим.
            // Детектор «мёртвого туннеля»: активная проба через ~2.5с. «Чёрная дыра» DPI показывает
            // «Подключено» без реального трафика — проба GET /ping сквозь туннель это ловит.
            QTimer::singleShot(kTunnelProbeDelayMs, this, [this]() {
                if (m_connectionUiController->isConnected() && !m_stealthFallbackPending) {
                    m_nvoApiController->probeTunnel();
                }
            });
        } else if (m_stealthWatchdog->isActive() && !m_connectionUiController->isConnectionInProgress()) {
            stopAwgWatch();
            // Туннель не поднялся вообще (нода недоступна/конфиг битый) — маршрут системы не захвачен,
            // сеть жива, можно запрашивать VLESS сразу, без разрыва.
            m_nvoApiController->connectViaStealthFallback();
        } else if (m_awgTunnelWasUp && !m_connectionUiController->isConnectionInProgress()) {
            // Сюда попадаем, когда рабочий awg-туннель оборвался сам — демон увидел, что рукопожатия
            // молчат, и деактивировал интерфейс (см. Daemon::checkLiveness). Раньше такого пути не было
            // вовсе: приложение показывало «Подключено» до ручного отключения, хотя трафик уже резался.
            // Осознанное «Отключить» сюда не приводит — его помечает closeConnectionByUser().
            m_awgTunnelWasUp = false;
            if (!m_connectionUiController->takeUserInitiatedClose()) {
                m_nvoApiController->reportTunnelDead(QStringLiteral("tunnel_lost"));   // рабочий awg оборвался сам
                m_nvoApiController->connectViaStealthFallback();
            }
        }
    });

    // Результат пробы живости туннеля (детектор «мёртвого туннеля»): «Подключено», но данные не идут.
    connect(m_nvoApiController, &NvoApiController::tunnelProbeFinished, this, [this](bool alive) {
        if (alive) {
            m_deadTunnelRetries = 0;   // рабочий туннель — счётчик смен нод обнуляем
#ifdef Q_OS_IOS
            IosController::Instance()->confirmTunnelAlive();   // 01.10.2026: подозрение сторожа живости не подтвердилось
#endif
            // 11.12.2026: туннель заведомо несёт данные — событие tunnel_up (или итог перехода) и отправка очереди.
            if (m_connectionUiController->isConnected() && !m_nvoApiController->serviceSwitching()) {
                m_nvoApiController->flushConnectionEvents();
                m_recoveryChain = false;   // данные идут: восстановление, если оно шло, закончено
                // Android: окно сообщило службе о мёртвом туннеле, а данные пошли (служба сама переподключилась
                // после смены сети и сообщение пропустила) — ждать исхода перебора незачем, срок «Авто» снимается.
                m_servicePathHandover->cancel();
                rearmSessionSentinel();    // 12.12.2026: дальше за живостью посреди сессии следит сторож
            }
        }
        if (alive || m_stealthFallbackPending || m_nvoApiController->serviceSwitching()
                || !m_connectionUiController->isConnected()) {
            return;
        }
        if (m_sessionSentinel->holding()) {
            return;   // ждём сеть устройства: молчание пробы сейчас не новость и не повод менять путь
        }
        if (!m_recoveryChain && m_nvoApiController->sessionProven() && sessionSentinelApplies()) {
            // 12.12.2026: данные в этой сессии уже шли, а сейчас проба молчит. Так бывает после сна и смены сети:
            // туннель перезапущен, а Wi-Fi ещё не вернулся. Посреди сессии это чаще пропавшая сеть устройства, чем
            // перекрытый путь, поэтому решает сторож: подтверждение, проверка сети и только потом действие.
            // Раньше такая проба сразу запускала перебор путей и серверов и без сети кончалась отключением.
            m_sessionSentinel->suspect();
            return;
        }
        handleDeadTunnel(false);
    });

    initSessionSentinel();

    // 21.12.2026: человек нажал «Подключить» или «Отключить» (окно, трей), вышел из аккаунта, либо
    // сессия истекла — всё, что оркестратор собирался сделать сам (следующий путь, уход на VLESS, другой сервер,
    // шаги сторожа), отменяется. Отложенные вызовы сверяют поколение попытки и после его смены не срабатывают.
    connect(m_connectionUiController, &ConnectionUiController::userCloseRequested, m_nvoApiController,
            &NvoApiController::cancelConnectAttempt);
    connect(m_connectionUiController, &ConnectionUiController::userConnectRequested, this,
            &CoreController::onUserConnectRequested);
    connect(m_nvoApiController, &NvoApiController::connectGenerationChanged, this, [this]() {
        stopAwgWatch();
        m_stealthFallbackPending = false;
        m_recoveryChain = false;
        m_awgTunnelWasUp = false;   // прежний туннель к новой попытке не относится; обрывом его снятие считать нельзя
        m_servicePathHandover->cancel();   // исход перебора в службе окну больше не нужен
        m_pathErrorClock.invalidate();
        m_sessionSentinel->disarm();
#ifdef AMNEZIA_DESKTOP
        // Человек отключается либо начата новая попытка: срок рукопожатия и его шаг проверки к ней не относятся.
        const bool checkWasRunning = m_reconnectWatch->checking();
        m_reconnectWatch->cancel();
        if (checkWasRunning) {
            // Туннель в этот миг мог быть остановлен шагом проверки. Если поколение сменило действие человека, туннелем
            // распорядится его операция слоя (отключение, новое подключение). Но поколение меняют и истёкшая сессия, и
            // новая попытка, запрос которой может не пройти, — тогда операции слоя не будет, и туннель остался бы
            // остановленным. Чуть погодя, если слой всё ещё в «переподключении», просим запустить туннель снова
            // (не остановлен — слой ответит «нет»).
            resumeTunnelAfterCancelledCheck(0);
        }
#endif
    });

    // NvoVPN connect-оркестрация: готовый awg .conf (или vless:// при фолбеке/Stealth) из POST /connect →
    // движок коннекта Amnezia. Держим ровно один сервер: удаляем прежние, импортируем свежий, подключаем.
#ifdef AMNEZIA_DESKTOP
    // Адрес туннеля AmneziaWG из ответа сервера: по нему проверка «есть ли сеть, кроме туннеля» узнаёт сам туннель.
    connect(m_nvoApiController, &NvoApiController::configReady, this,
            [this](const QString &, int, const QString &, const QString &, const QString &awgIp) {
                m_awgTunnelIp = awgIp.section(QLatin1Char('/'), 0, 0).trimmed();
            });
#endif
    connect(m_nvoApiController, &NvoApiController::configReady, this,
            [this](const QString &config, int, const QString &, const QString &, const QString &) {
                stopAwgWatch();
                // Пришёл свежий конфиг — отложенный (ещё не ушедший) фолбек больше не актуален.
                m_stealthFallbackPending = false;
                // 12.12.2026: новая попытка (нажатие, запасной путь, другой сервер) отменяет то, чем был занят сторож
                // живости; после её удачной пробы он взводится заново. Подъём того же пути самим сторожем — не в счёт.
                if (!m_sentinelRaising) {
                    m_sessionSentinel->disarm();
                }
                // Прежний туннель сейчас будет снесён ради нового: разрыв запланированный,
                // принимать его за обрыв связи нельзя (иначе смена страны уводила бы на VLESS).
                m_awgTunnelWasUp = false;
                // 21.12.2026: отметка прошлого «Отключить» к новой попытке не относится. Она снималась только при обрыве
                // AmneziaWG; после отключения с VLESS оставалась висеть, и первый настоящий обрыв AmneziaWG в следующей
                // сессии принимался за действие человека — без ухода на VLESS и без события.
                m_connectionUiController->takeUserInitiatedClose();
                while (m_serversController->getServersCount() > 0) {
                    m_serversController->removeServer(m_serversController->getServerId(0));
                }
                if (m_importController->extractConfigFromData(config)) {
                    m_importController->importConfig();
                    m_connectionUiController->openConnection();
                    m_nvoApiController->noteTunnelStarting();   // 11.12.2026: точка отсчёта времени подъёма туннеля
                    // Только для AWG в режиме «авто» сторожим handshake — иначе (VLESS/always/выкл) watchdog не нужен.
                    if (m_nvoApiController->lastProtocol() == QStringLiteral("amneziawg")
                            && m_nvoApiController->stealthMode() == 1) {
#if defined(MACOS_NE) && !defined(Q_OS_IOS)
                        // 07.10.2026: на macOS AWG через системное расширение встаёт за 3–4 с, а сторож ждал 3 с —
                        // рабочий туннель гасился и уходил на VLESS (Mac владельца: 14–20 с на подключение вместо ~4).
                        // Сколько ждать, подсказывает сервер (awg_watchdog_ms): 3 с там, где AWG режут (РФ, CN, IR, TM,
                        // страна не определилась) — быстрый уход на маскировку, как было; 10 с остальным.
                        // Нет подсказки (старый сервер) — 3 с, как было.
                        {
                            const int hint = m_nvoApiController->awgWatchdogHintMs();
                            m_stealthWatchdog->setInterval(hint >= 1000 && hint <= 30000 ? hint : 3000);
                        }
#endif
#if defined(Q_OS_ANDROID)
                        // 28.12.2026: на Android срок идёт не от этой строки, а от момента, когда служба сообщила
                        // «подключается». Между ними — системные окна разрешений (VPN, уведомления), которые человек
                        // читает сколько угодно, и запуск процесса службы. Раньше 3 с истекали прямо в окне
                        // разрешения: первое подключение новой установки уходило на VLESS, не начав AmneziaWG.
                        // Срок — подсказка сервера, как на macOS; нет подсказки — kAndroidAwgWatchdogMs.
                        {
                            const int hint = m_nvoApiController->awgWatchdogHintMs();
                            m_awgWatchFromHint = hint >= 1000 && hint <= 30000;
                            m_stealthWatchdog->setInterval(m_awgWatchFromHint ? hint : kAndroidAwgWatchdogMs);
                        }
                        m_awgWatchAwaitsService = true;
#else
                        m_stealthWatchdog->start();
#endif
                    }
                }
            });
}

// 29.12.2026: человек просит подключить не главной кнопкой: кнопка Start геймпада на Android (переключатель) либо
// пункт «Connect» в трее (не переключатель). Раньше такие входы поднимали конфигурацию, сохранённую
// при прошлом подключении, мимо сервера. Теперь решения те же, что у главной кнопки (PageNvoHome.qml,
// toggleConnection()): попытка ждёт ответа сервера — переключатель её отменяет, а вход, который переключателем не
// является, её не трогает (она и так идёт); приложение занято другим запросом — ничего; иначе — обычная попытка
// через сервер. Без входа в учётную запись показываем главное окно: человек увидит экран входа.
void CoreController::onUserConnectRequested(bool toggled)
{
    if (!m_nvoApiController->isAuthenticated()) {
        emit m_pageController->raiseMainWindow();
        return;
    }
    if (m_connectionUiController->isConnected() || m_connectionUiController->isConnectionInProgress()) {
        return;   // туннель уже есть либо поднимается или снимается: подключать нечего
    }
    if (m_nvoApiController->connectPending()) {
        if (toggled) {
            m_nvoApiController->cancelConnectAttempt();
        }
        return;
    }
    if (!m_nvoApiController->isBusy()) {
        m_nvoApiController->connectToSelected();
    }
}

// Туннель «подключён», а данные не идут (проба сквозь него не прошла). До 12.12.2026 этот код стоял прямо в обработчике
// пробы; вынесен, потому что сюда же приходит сторож живости посреди сессии — с уже снятым туннелем (tunnelDown).
void CoreController::handleDeadTunnel(bool tunnelDown)
{
    m_nvoApiController->reportTunnelDead(QStringLiteral("probe_fail"));   // «Подключено», но проба сквозь туннель не прошла
    if (!tunnelDown && m_awgTunnelWasUp && m_nvoApiController->stealthMode() == 1) {
        // awg «подключён», но трафик не идёт → рвём awg и уходим на VLESS (teardown-first, как обычный фолбек).
        startStealthFallback(true);
        return;
    }
    if (m_nvoApiController->hasNextPath()) {
        // 11.12.2026: VLESS «подключён», а данные не идут, и у этого же сервера есть ещё пути (через CDN, через
        // российские входы). Пробуем их раньше, чем менять сервер или показывать ошибку. На Android это делает служба.
        m_recoveryChain = true;
        if (tunnelDown) {
            m_nvoApiController->connectViaNextPath();   // туннель уже снят, маршрут вернулся — ждать нечего
        } else {
            startPathFallback();
        }
        return;
    }
#if defined(Q_OS_ANDROID)
    // 29.12.2026: на Android пути одного сервера перебирает служба, но о мёртвом пути сразу после подключения окно
    // узнаёт раньше неё: её сторожу живости нужны две неудачные пробы подряд. Раньше окно в этом месте само снимало
    // VPN (или просило другой сервер), и до запасных путей дело не доходило. Теперь оно сообщает службе, и та
    // переходит к следующему пути тем же перебором, что после обрыва посреди сессии.
    if (!tunnelDown && m_nvoApiController->serviceHasOtherPaths()) {
        qInfo() << "CoreController: проба туннеля не прошла, перебор путей передан службе";
        // В «Авто» у перебора есть срок: при мёртвом сервере незачем ждать все его пути, когда можно взять другой.
        m_servicePathHandover->begin(m_nvoApiController->selectedServerId() < 0);
        AndroidController::instance()->reportTunnelDead();
        return;
    }
#endif
    continueDeadTunnelOnAnotherServer(tunnelDown);
}

void CoreController::continueDeadTunnelOnAnotherServer(bool tunnelDown)
{
    // Прошлая карусель нод была давно — начинаем счёт заново (сети меняются).
    if (m_deadTunnelRetryAt.isValid()
            && m_deadTunnelRetryAt.secsTo(QDateTime::currentDateTime()) > kDeadTunnelForgetSec) {
        m_deadTunnelRetries = 0;
        m_deadTunnelRetryAt = {};
    }
    if (m_nvoApiController->selectedServerId() < 0 && m_deadTunnelRetries < kDeadTunnelMaxRetries) {
        // «Авто» и крайний протокол мёртв: молча пробуем следующую ноду. Порядок как в фолбеке —
        // сначала рвём туннель (иначе запрос за конфигом уйдёт в чёрную дыру), потом запрос.
        ++m_deadTunnelRetries;
        m_deadTunnelRetryAt = QDateTime::currentDateTime();
        m_recoveryChain = true;
        if (tunnelDown) {
            m_nvoApiController->connectAfterDeadTunnel();
        } else {
#if defined(Q_OS_ANDROID)
            AndroidController::instance()->noteDisconnectReason(AndroidController::kDisconnectDeadTunnel);
#endif
            m_connectionUiController->closeConnection();
            const int gen = m_nvoApiController->connectGeneration();
            QTimer::singleShot(kStealthRouteRestoreMs, this, [this, gen]() {
                // 21.12.2026: за паузу человек мог отключиться, выйти из аккаунта или подключиться сам — тогда не лезем.
                if (gen == m_nvoApiController->connectGeneration()) {
                    m_nvoApiController->connectAfterDeadTunnel();
                }
            });
        }
    } else {
        // Явно выбранная страна либо ноды кончились — честный статус вместо ложного «Подключено».
        m_recoveryChain = false;
        if (!tunnelDown) {
#if defined(Q_OS_ANDROID)
            AndroidController::instance()->noteDisconnectReason(AndroidController::kDisconnectDeadTunnel);
#endif
            m_connectionUiController->closeConnection();
        }
        m_nvoApiController->reportConnectFail(QStringLiteral("dead_tunnel"));
        emit m_pageController->showErrorMessage(
            tr("Соединение установлено, но данные не проходят — вероятно, ваша сеть блокирует VPN. "
               "Попробуйте другой сервер или другую сеть."));
    }
}

// 21.12.2026: путь VLESS не поднялся — движок сообщил об ошибке (не запустилось ядро, занят TUN, не разобрана
// конфигурация пути). Раньше на этом попытка кончалась: connect_fail и окно ошибки, остальные пути сервера не
// пробовались, хотя служба Android в таком случае идёт к следующему кандидату. Теперь идём и мы — тем же порядком, что
// после неудачной пробы (startPathFallback): снять то, что успело подняться, дождаться маршрута, поднять следующий путь.
// Другой сервер в «Авто» из-за ошибки движка не пробуем: такая ошибка обычно говорит об устройстве, а не о сервере,
// и перебор серверов только отложил бы сообщение человеку. AmneziaWG сюда не относится: с него на VLESS уводит
// сторож рукопожатия. На Android hasNextPath() всегда false — пути там ведёт служба.
// Список путей сервера живёт и после отключения, поэтому идём дальше, только если ошибка относится к туннелю,
// который мы сейчас поднимаем или держим: она пришла сменой состояния из «подключается», «подключено» или
// «переподключается», человек не нажимал «Отключить» и не вышел из аккаунта. Иначе запоздалая ошибка от снятия
// туннеля подняла бы следующий путь уже после того, как человек отключился.
bool CoreController::continueAfterPathError(int errorCode)
{
#if defined(Q_OS_IOS) || defined(MACOS_NE)
    // На iOS и macOS движок VLESS работает внутри сетевого расширения: его сбой приходит сменой статуса туннеля,
    // а не состоянием «ошибка». «Ошибку» (и «неизвестно») здесь сообщает только система: человек отказал в
    // разрешении на конфигурацию VPN, профиль VPN удалён или не сохранился, туннель не стартовал. К пути это не
    // относится: следующий путь упёрся бы в то же самое, а запрос разрешения появился бы снова сразу после отказа.
    // Поэтому здесь ошибка всегда заканчивает попытку, как раньше.
    Q_UNUSED(errorCode)
    Q_UNUSED(kPathErrorEchoMs)
    return false;
#else
    if (m_pathErrorClock.isValid() && m_pathErrorClock.elapsed() < kPathErrorEchoMs) {
        return true;   // отголосок той же неудачи — следующий путь уже на подходе
    }
    if (!m_connectionUiController->errorAfterActiveState() || m_connectionUiController->userInitiatedClosePending()
            || !m_nvoApiController->isAuthenticated()) {
        return false;
    }
    if (m_stealthFallbackPending || m_nvoApiController->serviceSwitching()
            || m_nvoApiController->lastProtocol() != QStringLiteral("vless") || !m_nvoApiController->hasNextPath()) {
        return false;
    }
    m_nvoApiController->reportPathError(errorCode);
    m_recoveryChain = true;
    m_pathErrorClock.start();
    startPathFallback();
    return true;
#endif
}

// ---- Сторож живости VLESS посреди сессии (12.12.2026). Автомат и его описание — SessionSentinel. ----

// Где сторож работает: только по слову сервера — session_watch_s > 0 в ответе /connect (число — интервал проб).
// Поля нет или оно 0 — сторож выключен на всех платформах. 21.12.2026: проверка «обычной сетью»
// сейчас снимает туннель вместе с kill switch, и до подъёма трафик всех программ идёт с настоящего адреса; пока
// проверка не переделана (перезапуск одного ядра при живом TUN и фильтрах), сервер это поле не присылает, и
// включиться сам сторож не должен ни на одной сборке. Android и iOS — никогда: на Android живость ведёт служба,
// на iOS приложение в фоне спит, и сторожить должно не оно.
bool CoreController::sessionSentinelApplies() const
{
#if defined(Q_OS_ANDROID) || defined(Q_OS_IOS)
    return false;
#else
    if (m_nvoApiController->sessionWatchHintS() <= 0) {
        return false;
    }
    return m_nvoApiController->lastProtocol() == QStringLiteral("vless") && m_nvoApiController->canReconnectSamePath();
#endif
}

void CoreController::rearmSessionSentinel()
{
    if (!sessionSentinelApplies()) {
        m_sessionSentinel->disarm();
        return;
    }
    SessionSentinel::Timing timing;
    const int hint = m_nvoApiController->sessionWatchHintS();
    if (hint > 0) {
        timing.idleMs = qBound(15, hint, 3600) * 1000;
    }
    m_sessionSentinel->setTiming(timing);
    m_sessionSentinel->arm();
}

void CoreController::initSessionSentinel()
{
    m_sessionSentinel = new SessionSentinel(this);

    // Шаг 1: проба сквозь туннель. Пока туннель поднимается или меняется, не спрашиваем — сторож подождёт сам.
    connect(m_sessionSentinel, &SessionSentinel::tunnelProbeWanted, this, [this]() {
        if (m_connectionUiController->isConnected() && !m_stealthFallbackPending
                && !m_nvoApiController->serviceSwitching()) {
            m_nvoApiController->probeTunnel(2, true);
        }
    });
    connect(m_nvoApiController, &NvoApiController::sessionProbeFinished, this, [this](bool alive) {
        if (alive && m_connectionUiController->isConnected() && !m_stealthFallbackPending
                && !m_nvoApiController->serviceSwitching()) {
            m_recoveryChain = false;
            m_nvoApiController->flushConnectionEvents();   // события могли ждать связи (в том числе tunnel_up после ожидания сети)
        }
        m_sessionSentinel->tunnelProbeResult(alive);
    });

    // Шаг 2: молчание подтверждено. Сети нет вовсе — туннель не трогаем; иначе снимаем его, чтобы проверить связь.
    connect(m_sessionSentinel, &SessionSentinel::teardownWanted, this, [this]() {
        if (!m_connectionUiController->isConnected() || m_stealthFallbackPending
                || m_nvoApiController->serviceSwitching() || !sessionSentinelApplies()) {
            m_sessionSentinel->disarm();   // туннель уже снимают или меняют без нас
            return;
        }
        if (!deviceHasNetworkLink()) {
            qInfo() << "Сторож живости: проба сквозь туннель молчит, сетевых интерфейсов с адресом нет — ждём сеть";
            m_sessionSentinel->noNetwork();
            return;
        }
        qInfo() << "Сторож живости: проба сквозь туннель молчит — снимаем туннель и проверяем связь обычной сетью";
        stopAwgWatch();
        m_stealthFallbackPending = true;   // состояния от снятия туннеля — не обрыв и не ручное отключение
        m_connectionUiController->closeConnection();
    });
    connect(m_sessionSentinel, &SessionSentinel::directProbeWanted, this, [this]() { startDirectProbeWhenDown(0); });
    connect(m_nvoApiController, &NvoApiController::directProbeFinished, this, [this](bool online) {
        if (m_stealthFallbackPending) {
            m_sessionSentinel->directProbeResult(online);
        } else {
            m_sessionSentinel->disarm();   // за это время человек сам начал новое подключение
        }
    });

    // Шаг 3: тот же путь поднимается заново. Связи нет — просто возвращаем туннель и ждём; связь есть — путь умер.
    connect(m_sessionSentinel, &SessionSentinel::raiseWanted, this, [this](bool networkOk) {
        if (!m_stealthFallbackPending) {
            m_sessionSentinel->disarm();   // человек сам начал новое подключение — его попытку не перебиваем
            return;
        }
        m_stealthFallbackPending = false;
        if (!networkOk) {
            qInfo() << "Сторож живости: связи у устройства нет — возвращаем тот же путь и ждём сеть";
            m_sentinelRaising = true;
            m_nvoApiController->reconnectSamePath(false);
            m_sentinelRaising = false;
            return;
        }
        // Связь есть, а сквозь туннель данные не шли: путь мёртв или завис.
        m_nvoApiController->reportTunnelDead(QStringLiteral("probe_fail"));
        m_recoveryChain = true;
        const QDateTime now = QDateTime::currentDateTime();
        const bool raisedRecently = m_lastSameRaiseAt.isValid() && m_lastSameRaiseAt.secsTo(now) < kSameRaiseMemorySec;
        const bool hasWhereToGo = m_nvoApiController->hasNextPath() || m_nvoApiController->selectedServerId() < 0;
        if (raisedRecently && hasWhereToGo) {
            qInfo() << "Сторож живости: путь снова замолчал вскоре после подъёма — уходим на запасной";
            handleDeadTunnel(true);
            return;
        }
        // Первым делом — тот же путь заново: зависшее соединение и перезапуск сервера лечатся этим, а порядок путей,
        // выбранный сервером, сохраняется. Не заработает — обычная ветка поведёт дальше (запасной путь, другой сервер).
        qInfo() << "Сторож живости: связь есть, путь молчал — поднимаем его заново";
        m_lastSameRaiseAt = now;
        m_sentinelRaising = true;
        m_nvoApiController->reconnectSamePath(true);
        m_sentinelRaising = false;
    });
}

// Проверка обычной сетью имеет смысл, только когда туннель действительно снят и маршрут вернулся. Снятие идёт
// не мгновенно (служба останавливает xray и tun2socks), поэтому ждём состояния «отключено», а не фиксированную паузу.
void CoreController::startDirectProbeWhenDown(int waitedMs)
{
    if (!m_stealthFallbackPending) {
        m_sessionSentinel->disarm();   // человек сам начал новое подключение
        return;
    }
    if (!m_sessionSentinel->switching()) {
        return;   // сторож уже ушёл из этого шага (срок ожидания вышел) — запоздавший вызов
    }
    const bool down = !m_connectionUiController->isConnected() && !m_connectionUiController->isConnectionInProgress();
    if (!down && waitedMs < kTeardownWaitMaxMs) {
        QTimer::singleShot(kTeardownPollMs, this, [this, waitedMs]() { startDirectProbeWhenDown(waitedMs + kTeardownPollMs); });
        return;
    }
    if (waitedMs > 0) {
        // Туннель сняли только что: даём маршруту вернуться на обычную сеть.
        QTimer::singleShot(kTeardownSettleMs, this, [this]() {
            if (m_stealthFallbackPending && m_sessionSentinel->switching()) {
                m_nvoApiController->probeDirect();
            }
        });
        return;
    }
    m_nvoApiController->probeDirect();
}

#ifdef AMNEZIA_DESKTOP
// ---- Срок на рукопожатие AmneziaWG при переподключении (22.12.2026). Автомат и его описание — ReconnectHandshakeWatch. ----

// Условия срока. Туннель — AmneziaWG, и уйти с него есть куда и можно:
//  - маскировка не выключена (при «выкл» запасной протокол не запрашивается вовсе);
//  - туннель этого запуска поднят через сервер (известен сервер последнего запроса) и вход выполнен. Туннель,
//    который приложение в этом запуске через сервер не поднимало (он застал запуск уже поднятым; до 29.12.2026
//    так же поднимали трей и автозапуск — по сохранённой конфигурации), остаётся без срока, как раньше;
//  - строгий KillSwitch выключен: при нём служба и при остановленном туннеле не выпускает наружу никого, кроме себя,
//    и приложение до сервера не достучится — ни проверить связь, ни запросить запасной протокол;
//  - человек не отключается, и туннель не снимает другой переход оркестратора.
bool CoreController::awgRehandshakeEligible() const
{
    return !m_stealthFallbackPending && !m_nvoApiController->serviceSwitching()
            && m_nvoApiController->lastProtocol() == QStringLiteral("amneziawg")
            && m_nvoApiController->stealthMode() != 0
            && m_nvoApiController->lastConnectServerId() >= 0 && m_nvoApiController->isAuthenticated()
            && !m_connectionUiController->userInitiatedClosePending()
            && !m_settingsController->isStrictKillSwitchEnabled();
}

void CoreController::feedReconnectWatch()
{
    m_reconnectWatch->layerChanged(m_connectionUiController->isReconnecting(), awgRehandshakeEligible());
}

// Шаг проверки отменён сменой поколения попытки (см. обработчик connectGenerationChanged). Через полторы секунды,
// если слой всё ещё в «переподключении», просим запустить туннель снова. Пока идёт запрос к серверу (новая попытка
// ждёт конфигурацию), не запускаем: запрос шёл бы в запущенный туннель без рукопожатия и не вернулся бы — ждём его
// исхода. Ответ с конфигурацией заменит туннель новым подключением, и тогда слой будет уже не в «переподключении».
void CoreController::resumeTunnelAfterCancelledCheck(int waitedMs)
{
    constexpr int settleMs = 1500;
    constexpr int maxWaitMs = 21000;   // дольше не ждём: слой и сам не держит туннель остановленным дольше 30 с
    QTimer::singleShot(settleMs, this, [this, waitedMs]() {
        if (!m_connectionUiController->isReconnecting() || m_reconnectWatch->checking()) {
            return;   // туннелем распорядилась операция слоя либо идёт уже новый шаг проверки
        }
        if (m_nvoApiController->isBusy() && waitedMs + settleMs < maxWaitMs) {
            resumeTunnelAfterCancelledCheck(waitedMs + settleMs);
            return;
        }
        QMetaObject::invokeMethod(m_vpnConnection.get(), &VpnConnection::resumeReconnectingTunnel, Qt::QueuedConnection);
    });
}

void CoreController::initReconnectWatch()
{
    m_reconnectWatch = new ReconnectHandshakeWatch(this);

    connect(m_reconnectWatch, &ReconnectHandshakeWatch::networkCheckWanted, this,
            [this]() { m_reconnectWatch->networkAnswer(deviceHasNetworkBesidesAwgTunnel(m_awgTunnelIp)); });

    // Режим маскировки меняют в настройках, вход и выход из аккаунта тоже не меняют состояние подключения —
    // условия сверяем сразу.
    connect(m_nvoApiController, &NvoApiController::stealthModeChanged, this, [this]() { feedReconnectWatch(); });
    connect(m_nvoApiController, &NvoApiController::authenticationChanged, this, [this]() { feedReconnectWatch(); });

    // Шаг 1. Срок вышел при наличии сети. Режут ли UDP либо связи с сервером нет вовсе, при поднятом туннеле не
    // узнать: фильтры службы выпускают мимо него только саму службу. Останавливаем туннель, чтобы проверить. Слой
    // при этом остаётся в «переподключении» и держит тот же объект протокола: окно и трей ничего не замечают, а
    // адрес сервера, уже определённый по имени, не теряется (без связи его было бы не определить заново).
    connect(m_reconnectWatch, &ReconnectHandshakeWatch::suspendWanted, this, [this]() {
        if (!m_connectionUiController->isReconnecting() || !awgRehandshakeEligible()) {
            m_reconnectWatch->cancel();   // состояние сменилось либо условия больше не выполняются: туннель не трогаем
            return;
        }
        qInfo() << "Срок рукопожатия AmneziaWG вышел (ступень" << m_reconnectWatch->step() + 1 << "," << m_reconnectWatch->stepMs() / 1000
                << "с): останавливаем туннель и проверяем связь с сервером";
        QMetaObject::invokeMethod(m_vpnConnection.get(), &VpnConnection::suspendReconnectingTunnel, Qt::QueuedConnection);
    });
    connect(m_vpnConnection.get(), &VpnConnection::tunnelSuspendFinished, this, [this](bool suspended) {
        if (suspended && m_reconnectWatch->state() != ReconnectHandshakeWatch::State::Suspending) {
            // Слой остановил туннель, а этого ответа уже никто не ждёт: шаг отменён либо начался другой эпизод
            // (просьба дошла до слоя позже). Держать туннель остановленным некому — просим запустить его снова.
            qInfo() << "Срок рукопожатия AmneziaWG: остановка туннеля уже не нужна — запускаем его снова";
            QMetaObject::invokeMethod(m_vpnConnection.get(), &VpnConnection::resumeReconnectingTunnel, Qt::QueuedConnection);
            return;
        }
        m_reconnectWatch->suspended(suspended);
    });

    // Шаг 2. Туннель остановлен, маршрут вернулся: отвечает ли напрямую хотя бы одна наша база.
    connect(m_reconnectWatch, &ReconnectHandshakeWatch::probeWanted, this, [this]() { m_nvoApiController->probeApiDirect(); });
    connect(m_nvoApiController, &NvoApiController::apiDirectProbeFinished, this, [this](bool apiReachable) {
        if (m_reconnectWatch->state() == ReconnectHandshakeWatch::State::Probing) {
            qInfo() << "Срок рукопожатия AmneziaWG: проверка связи —"
                    << (apiReachable ? "база ответила" : "ни одна база не ответила");
        }
        m_reconnectWatch->probeAnswer(apiReachable);
    });

    // Шаг 3а. База ответила: запрос за запасным протоколом пройдёт — уходим. Маршрут уже на обычной сети (туннель
    // остановлен до проверки), поэтому запрос уходит сразу, без паузы, которую держит обычный уход.
    connect(m_reconnectWatch, &ReconnectHandshakeWatch::fallbackWanted, this, [this]() {
        if (!m_connectionUiController->isReconnecting()) {
            return;   // слой уже не в «переподключении»: туннелем распоряжается другая операция
        }
        if (!awgRehandshakeEligible()) {
            // За секунды проверки условия изменились (маскировку выключили, вышли из аккаунта): запасной протокол
            // запросить нельзя. Оставить туннель остановленным тоже нельзя — запускаем его снова.
            qInfo() << "Срок рукопожатия AmneziaWG: условия ухода больше не выполняются — запускаем тот же туннель снова";
            QMetaObject::invokeMethod(m_vpnConnection.get(), &VpnConnection::resumeReconnectingTunnel, Qt::QueuedConnection);
            return;
        }
        qInfo() << "Срок рукопожатия AmneziaWG: уходим на запасной протокол";
        m_awgTunnelWasUp = false;            // туннель снимаем сами: обрывом рабочего туннеля это считать нельзя
        m_nvoApiController->reportTunnelDead(QStringLiteral("awg_rehandshake_timeout"));   // рабочий туннель не вернулся
        m_connectionUiController->closeConnection();          // остановленный туннель снимается совсем
        m_nvoApiController->connectViaStealthFallback();      // «занято» выставляется сразу: экран остаётся «в процессе»
    });

    // Шаг 3б. Ни одна база не ответила: уходить некуда. Запускаем тот же туннель снова — он ждёт рукопожатие дальше,
    // под фильтрами, как до появления срока; автомат продолжит со следующей ступени. Ни окна ошибки, ни отметки о
    // провале AmneziaWG, ни событий: туннель не виноват, и для учёта это тот же туннель той же попытки.
    connect(m_reconnectWatch, &ReconnectHandshakeWatch::resumeWanted, this, [this]() {
        qInfo() << "Срок рукопожатия AmneziaWG: запускаем тот же туннель снова и ждём рукопожатие";
        QMetaObject::invokeMethod(m_vpnConnection.get(), &VpnConnection::resumeReconnectingTunnel, Qt::QueuedConnection);
    });
    connect(m_vpnConnection.get(), &VpnConnection::tunnelResumeFinished, this, [this](bool resumed) {
        const ReconnectHandshakeWatch::State state = m_reconnectWatch->state();
        if (resumed && (state == ReconnectHandshakeWatch::State::Suspending || state == ReconnectHandshakeWatch::State::Settling
                        || state == ReconnectHandshakeWatch::State::Probing)) {
            // Туннель запущен не по слову автомата посреди его шага проверки: это страховка слоя (шаг затянулся —
            // например, устройство уснуло) либо запоздавшая просьба после отмены прежнего шага. Шаг потерял смысл:
            // проверять связь при поднятом туннеле нельзя, проба всегда дала бы «не ответила». Начинаем срок заново.
            qInfo() << "Срок рукопожатия AmneziaWG: туннель запущен помимо шага проверки — срок начинается заново";
            m_reconnectWatch->cancel();
        } else {
            m_reconnectWatch->resumed(resumed);
        }
        if (!m_reconnectWatch->active()) {
            // Автомат выключен. Если слой по-прежнему переподключает туннель (он запущен и ждёт рукопожатие; на
            // ответ «нет» это значит, что туннель и не был остановлен) и условия срока выполняются, срок идёт заново.
            feedReconnectWatch();
        }
    });

    // Слой так и не ответил на просьбу запустить туннель. Молча оставить человека без туннеля нельзя: снимаем
    // подключение и сообщаем.
    connect(m_reconnectWatch, &ReconnectHandshakeWatch::resumeFailed, this, [this]() {
        qWarning() << "Срок рукопожатия AmneziaWG: слой не подтвердил запуск туннеля";
        m_awgTunnelWasUp = false;   // сообщаем сами, ниже: ветка «рабочий туннель оборвался» второй раз не нужна
        m_connectionUiController->closeConnection();
        // Общее окно ошибки, а не сигнал главной страницы: его видно с любой страницы приложения.
        emit m_pageController->showErrorMessage(NvoApiController::tr("Не удалось подключиться, попробуйте позже"));
    });
}

#endif
// Фолбек AWG→VLESS, когда туннель ПОДНЯЛСЯ, но handshake не пришёл (DPI режет UDP).
// Порядок важен: к этому моменту система уже увела дефолтный маршрут в мёртвый awg-туннель,
// поэтому запрос за VLESS-конфигом ушёл бы в чёрную дыру (проверено дампом: POST ретрансмитился
// 10 раз без единого ответа). Сначала рвём туннель — маршрут возвращается на физический интерфейс
// за ~1 сек — и только потом идём на бэкенд.
// Снять сторожа рукопожатия AmneziaWG целиком: и идущий срок, и отметку «срок начнётся, когда служба сообщит
// „подключается“» (она бывает только на Android, см. configReady).
void CoreController::stopAwgWatch()
{
    m_stealthWatchdog->stop();
    m_awgWatchAwaitsService = false;
}

void CoreController::startStealthFallback(bool afterProbe)
{
    if (m_stealthFallbackPending) {
        return;
    }
    stopAwgWatch();
    m_stealthFallbackPending = true;

#if defined(Q_OS_ANDROID)
    // Туннель снимает окно, а не человек: служба узнаёт причину раньше самой команды.
    AndroidController::instance()->noteDisconnectReason(afterProbe ? AndroidController::kDisconnectDeadTunnel
                                                                   : AndroidController::kDisconnectTimeout);
#else
    Q_UNUSED(afterProbe)
#endif
    m_connectionUiController->closeConnection();

    const int gen = m_nvoApiController->connectGeneration();
    QTimer::singleShot(kStealthRouteRestoreMs, this, [this, gen]() {
        // За эту паузу человек мог нажать «Подключить» или «Отключить» либо выйти из аккаунта: поколение попытки
        // сменилось, флаг сброшен — отложенный фолбек отменяется (21.12.2026: раньше отменяло только «Подключить»,
        // и только если ответ сервера успевал прийти до таймера).
        if (!m_stealthFallbackPending || gen != m_nvoApiController->connectGeneration()) {
            return;
        }
        m_stealthFallbackPending = false;
        m_nvoApiController->connectViaStealthFallback();
    });
}

// Следующий путь того же сервера (11.12.2026; Windows, macOS, iOS, Linux). Порядок тот же, что у ухода с awg:
// сначала снимаем мёртвый туннель и ждём, пока система вернёт маршрут, потом поднимаем новый путь. Запроса к серверу
// нет — конфигурация пути уже лежит в ответе /connect, NvoApiController отдаст её тем же сигналом configReady.
void CoreController::startPathFallback()
{
    if (m_stealthFallbackPending) {
        return;
    }
    stopAwgWatch();
    m_stealthFallbackPending = true;   // состояния от снятия туннеля — не обрыв и не повод для второго перехода

    m_connectionUiController->closeConnection();

    const int gen = m_nvoApiController->connectGeneration();
    QTimer::singleShot(kStealthRouteRestoreMs, this, [this, gen]() {
        // За паузу человек мог нажать «Подключить» или «Отключить» либо выйти из аккаунта (поколение попытки сменилось,
        // флаг сброшен) — следующий путь не поднимаем.
        if (!m_stealthFallbackPending || gen != m_nvoApiController->connectGeneration()) {
            return;
        }
        m_stealthFallbackPending = false;
        m_nvoApiController->connectViaNextPath();
    });
}

void CoreController::initAndroidController()
{
#ifdef Q_OS_ANDROID
    if (!AndroidController::initLogging()) {
        qFatal("Android logging initialization failed");
    }
    AndroidController::instance()->setSaveLogs(m_appSettingsRepository->isSaveLogs());
    AndroidController::instance()->setScreenshotsEnabled(m_appSettingsRepository->isScreenshotsEnabled());

    if (!AndroidController::instance()->initialize()) {
        qFatal("Android controller initialization failed");
    }

    // §5.7: служба сама переключает путь при обрыве. На время перерейса оркестратор молчит
    // (иначе разрыв мёртвого awg он принял бы за обрыв и запустил бы свой фолбек параллельно),
    // а по успеху — запоминает путь (липкое «только CDN» для сервера) и показывает бейдж маскировки.
    connect(AndroidController::instance(), &AndroidController::protoSwitching, this, [this]() {
        stopAwgWatch();
        m_nvoApiController->noteProtoSwitching();
    });
    connect(AndroidController::instance(), &AndroidController::protoSwitched, this,
            [this](const QString &path, int serverId) {
                m_awgTunnelWasUp = false;
                m_nvoApiController->noteProtoSwitched(path, serverId);
                m_nvoApiController->clearAutoConnectFlag();
                m_servicePathHandover->switched();
            });
    // 29.12.2026: перебор, начатый по сообщению окна (handleDeadTunnel), кончился ничем, туннель снят. Общей ошибки
    // служба в этом случае не шлёт: что показать человеку, решает окно (ServicePathHandover::pathsExhausted).
    connect(AndroidController::instance(), &AndroidController::protoSwitchFailed, this, [this]() {
        m_nvoApiController->noteProtoSwitchFailed();
        m_servicePathHandover->switchFailed();
    });
    // 28.12.2026: сторож рукопожатия AmneziaWG взводит только «подключается» от службы — то есть момент, когда она
    // получила конфиг и начала поднимать туннель. Ничто другое его не взводит. «Отключено» или «ошибка», пришедшие
    // раньше, на VLESS не ведут (ветка явного сбоя требует идущего срока) и отметку не снимают: если служба после
    // этого всё же начнёт подключение, срок пойдёт с этого места.
    connect(AndroidController::instance(), &AndroidController::vpnStateChanged, this,
            [this](AndroidController::ConnectionState state) {
                if (state != AndroidController::ConnectionState::CONNECTING || !m_awgWatchAwaitsService) {
                    return;
                }
                m_awgWatchAwaitsService = false;
                m_stealthWatchdog->start();
                qInfo() << "Сторож рукопожатия AmneziaWG взведён: срок" << m_stealthWatchdog->interval() << "мс,"
                        << (m_awgWatchFromHint ? "подсказка сервера" : "значение по умолчанию");
            });
    // Человек отказал в разрешении VPN: попытка закончена, сторожить нечего.
    connect(AndroidController::instance(), &AndroidController::vpnPermissionRejected, this, [this]() {
        m_awgWatchAwaitsService = false;
    });

    if (m_engine) {
        m_engine->addImageProvider(QLatin1String("installedAppImage"), new InstalledAppsImageProvider);
    }
#endif
}

void CoreController::initAppleController()
{
#ifdef Q_OS_IOS
    IosController::Instance()->initialize();
    QTimer::singleShot(0, this, [this]() { NvoVPN::toggleScreenshots(m_appSettingsRepository->isScreenshotsEnabled()); });
    // 01.10.2026 (аудит M-7): IosController больше не рвёт awg сам по счётчику «много tx, мало rx» — он просит пробу.
    // Проба GET /ping идёт сквозь туннель; её исход разбирает обработчик tunnelProbeFinished ниже (жив → продолжаем,
    // мёртв → teardown-first и уход на VLESS, как при любом мёртвом туннеле).
    connect(IosController::Instance(), &IosController::tunnelSuspect, this, [this]() {
        if (m_connectionUiController->isConnected() && !m_stealthFallbackPending) {
            m_nvoApiController->probeTunnel();
        } else {
            IosController::Instance()->confirmTunnelAlive();   // уже рвём/переключаемся — подозрение не считаем
        }
    });
#endif
#if defined(MACOS_NE) && !defined(Q_OS_IOS)
    // 01.10.2026 (аудит D-15): сигнал «расширение ждёт одобрения» никто не слушал — человек видел бесконечное
    // «Подключаем…» и не знал, что macOS ждёт его разрешения (главная причина обращений «на Mac не подключается»).
    // 06.10.2026 (тикет 357): с macOS 15 одобрение переехало из «Конфиденциальность и безопасность» в «Объекты входа
    // и расширения», а строка «Сетевые расширения» открывается кнопкой ⓘ. Названия пунктов во всех переводах сверены
    // с системной локализацией macOS (LoginItems, SettingsSystemExtensionController, SecurityPrivacy, GeneralSettings).
    connect(IosController::Instance(), &IosController::systemExtensionNeedsApproval, this, [this]() {
        const bool sequoiaOrLater =
            QOperatingSystemVersion::current() >= QOperatingSystemVersion(QOperatingSystemVersion::MacOS, 15);
        emit m_pageController->showErrorMessage(sequoiaOrLater
            ? tr("macOS ждёт разрешения для сетевого расширения NvoVPN. Откройте «Системные настройки» → «Основные» → "
                 "«Объекты входа и расширения». В разделе «Расширения» нажмите ⓘ у строки «Сетевые расширения», "
                 "включите NvoVPN и нажмите «Готово». Затем нажмите на щит ещё раз.")
            : tr("macOS ждёт разрешения для сетевого расширения NvoVPN. Откройте «Системные настройки» → "
                 "«Конфиденциальность и безопасность». Внизу, у строки о заблокированной загрузке системного ПО "
                 "программы «NvoVPN», нажмите «Разрешить». Затем нажмите на щит ещё раз."));
    });
    // Запуск не из «Программ» (окно .dmg, «Загрузки»): macOS не регистрирует расширение, строки «Сетевые расширения» нет.
    connect(IosController::Instance(), &IosController::systemExtensionWrongLocation, this, [this]() {
        emit m_pageController->showErrorMessage(
            tr("NvoVPN открыт не из папки «Программы», а macOS включает сетевое расширение только оттуда. Закройте NvoVPN, "
               "перетащите его в папку «Программы» (в окне установщика это папка Applications) и откройте оттуда."));
    });
    connect(IosController::Instance(), &IosController::systemExtensionFailed, this, [this](int code) {
        emit m_pageController->showErrorMessage(
            tr("macOS не смогла включить сетевое расширение NvoVPN (ошибка %1). Перезагрузите Mac и нажмите на щит "
               "ещё раз. Если не поможет, напишите в поддержку.").arg(code));
    });
#endif
}

void CoreController::initLogging()
{
#if !defined(Q_OS_ANDROID) && !defined(Q_OS_IOS)
    bool enabled = m_appSettingsRepository->isSaveLogs();
    if (enabled) {
        if (!Logger::init(false)) {
            qWarning() << "Initialization of debug subsystem failed";
        }
    }
    // Переключатель для стенда (переменная окружения NVOVPN_KEYCHAIN_TEST): если включён — пометка первой
    // строкой журнала этого запуска, чтобы поддержка видела это по журналу.
    SecureQSettings::announceKeychainTestMode();
    Logger::setServiceLogsEnabled(enabled);
#endif
}

void CoreController::initSignalHandlers()
{
    m_signalHandlers = new CoreSignalHandlers(this, this);
    m_signalHandlers->initAllHandlers();

    // Trigger initial update after handlers are connected
    m_serversUiController->updateModel();
    if (m_serversUiController->hasServersFromGatewayApi()) {
        m_apiNewsUiController->fetchNews(false);
    }
}

void CoreController::updateTranslator(const QLocale &locale)
{
    if (!m_translator->isEmpty()) {
        QCoreApplication::removeTranslator(m_translator);
    }

    QStringList availableTranslations;
    QDirIterator it(":/translations", QStringList("amneziavpn_*.qm"), QDir::Files);
    while (it.hasNext()) {
        availableTranslations << it.next();
    }

    // This code allow to load translation for the language only, without country code
    const QString lang = locale.name().split("_").first();
    const QString translationFilePrefix = QString(":/translations/amneziavpn_") + lang;
    QString strFileName = QString(":/translations/amneziavpn_%1.qm").arg(locale.name());
    for (const QString &translation : availableTranslations) {
        if (translation.contains(translationFilePrefix)) {
            strFileName = translation;
            break;
        }
    }

    if (m_translator->load(strFileName)) {
        QCoreApplication::installTranslator(m_translator);
    } else {
        if (m_translator->load(QString(":/translations/amneziavpn_en.qm"))) {
            QCoreApplication::installTranslator(m_translator);
        }
    }

    if (m_engine) {
        m_engine->retranslate();
    }

    emit translationsUpdated();
    if (m_languageUiController) {
        emit websiteUrlChanged(m_languageUiController->getCurrentSiteUrl());
    }
}

void CoreController::setQmlRoot()
{
    if (m_engine && m_systemController) {
        m_systemController->setQmlRoot(m_engine->rootObjects().value(0));
    }
}

PageController* CoreController::pageController() const
{
    return m_pageController;
}

void CoreController::openConnectionByIndex(int serverIndex)
{
    const QString serverId =
        m_serversUiController ? m_serversUiController->getServerId(serverIndex) : QString();
    if (serverId.isEmpty()) {
        return;
    }
    if (m_serversController) {
        m_serversController->setDefaultServer(serverId);
    }
    m_connectionUiController->toggleConnection();
}

void CoreController::importConfigFromData(const QString &data)
{
    if (!m_importController)
        return;

    if (m_importController->extractConfigFromData(data)) {
        m_importController->importConfig();
    }
}
