#include "coreSignalHandlers.h"

#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QTimer>
#include <QWindow>

#include "core/utils/selfhosted/sshSession.h"
#include "core/utils/errorCodes.h"
#include "core/utils/routeModes.h"
#include "core/controllers/coreController.h"
#include "core/controllers/updatePromptScheduler.h"
#include "core/repositories/secureServersRepository.h"
#include "core/utils/serverConfigUtils.h"
#include "core/repositories/secureAppSettingsRepository.h"
#include "vpnConnection.h"
#include "ui/controllers/qml/pageController.h"
#include "ui/controllers/connectionUiController.h"
#include "ui/controllers/settingsUiController.h"
#include "ui/controllers/serversUiController.h"
#include "ui/controllers/ipSplitTunnelingUiController.h"
#include "ui/controllers/allowedDnsUiController.h"
#include "ui/controllers/appSplitTunnelingUiController.h"
#include "ui/controllers/languageUiController.h"
#include "ui/controllers/selfhosted/installUiController.h"
#include "ui/controllers/importUiController.h"
#include "ui/controllers/api/nvoApiController.h"
#include "ui/controllers/api/subscriptionUiController.h"
#include "ui/controllers/updateUiController.h"
#include "ui/models/serversModel.h"
#include "core/controllers/serversController.h"
#include "core/controllers/ipSplitTunnelingController.h"
#include "core/controllers/appSplitTunnelingController.h"
#include "core/controllers/selfhosted/usersController.h"
#include "core/controllers/settingsController.h"
#include "core/controllers/selfhosted/installController.h"
#include "core/controllers/selfhosted/exportController.h"
#include "core/controllers/connectionController.h"
#include "ui/models/clientManagementModel.h"
#include "ui/controllers/api/apiNewsUiController.h"
#include "ui/models/containersModel.h"
#include "core/utils/containerEnum.h"

#if !defined(Q_OS_ANDROID) && !defined(Q_OS_IOS)
    #include "ui/utils/notificationHandler.h"
    #include "ui/utils/systemTrayNotificationHandler.h"
#endif

#ifdef Q_OS_ANDROID
    #include "platforms/android/android_controller.h"
#endif

#ifdef Q_OS_IOS
    #include "platforms/ios/ios_controller.h"
    #include <NvoVPN-Swift.h>
#endif

CoreSignalHandlers::CoreSignalHandlers(CoreController* coreController, QObject* parent)
    : QObject(parent),
      m_coreController(coreController)
{
}

void CoreSignalHandlers::initAllHandlers()
{
    initErrorMessagesHandler();
    initSettingsSplitTunnelingHandler();
    initInstallControllerHandler();
    initExportControllerHandler();
    initImportControllerHandler();
    initApiCountryModelUpdateHandler();
    initSubscriptionRefreshHandler();
    initAdminConfigRevokedHandler();
    initPassphraseRequestHandler();
    initTranslationsUpdatedHandler();
    initLanguageHandler();
    // 29.12.2026: автоподключение при запуске ведёт только главный экран (PageNvoHome: список серверов загружен →
    // NvoApi.connectToSelectedAuto()), то есть через запрос к серверу. Прежний обработчик через секунду после
    // запуска звал ConnectionUiController::toggleConnection(): без запроса к серверу поднимал конфигурацию,
    // сохранённую при прошлом подключении (без путей сервера, без сторожей и без событий), а если туннель к этому
    // моменту уже был поднят — снимал его. Тумблер в настройках остаётся: он включает автоподключение экрана.
    initAmneziaDnsToggledHandler();
    initServersModelUpdateHandler();
    initClientManagementModelUpdateHandler();
    initSitesModelUpdateHandler();
    initAllowedDnsModelUpdateHandler();
    initAppSplitTunnelingModelUpdateHandler();
    initPrepareConfigHandler();
    initUnsupportedConnectDrawerHandler();
    initStrictKillSwitchHandler();
    initAndroidSettingsHandler();
    initAndroidConnectionHandler();
    initIosImportHandler();
    initIosSettingsHandler();
    initNotificationHandler();
    initUpdateFoundHandler();
}

void CoreSignalHandlers::initErrorMessagesHandler()
{
    connect(m_coreController->m_connectionUiController, &ConnectionUiController::connectionErrorOccurred, this, [this](ErrorCode errorCode) {
        // 21.12.2026: не поднялся один путь VLESS, а у сервера есть ещё пути — оркестратор уже поднимает следующий.
        // Ошибку человеку не показываем и итог попытки не сообщаем: они будут, если не заработает ни один путь.
        // Отметку авто-старта не трогаем — она относится ко всей попытке, а не к одному пути.
        if (m_coreController->continueAfterPathError(static_cast<int>(errorCode))) {
            m_coreController->m_connectionController->setConnectionState(Vpn::ConnectionState::Disconnected);
            return;
        }
        // Авто-коннект при старте иногда падает по гонке инициализации (ручной коннект секундой позже
        // уже работает), а на Android ЛЮБАЯ ошибка коннекта — это generic «ErrorCode 1000». Не пугаем
        // пользователя этим диалогом на каждом запуске: если упавшая попытка была авто-стартовой —
        // тихо остаёмся отключёнными (юзер/фолбек подключат). Ошибки РУЧНЫХ попыток показываем как прежде.
        const bool wasAuto = m_coreController->m_nvoApiController->takeAutoConnectFlag();
        const bool inGrace = m_coreController->m_nvoApiController->inStartupGrace();
        // 11.12.2026: событие connect_fail на сервер (не Android — там шлёт служба); показ ошибки человеку не меняется.
        m_coreController->m_nvoApiController->reportTunnelError(static_cast<int>(errorCode));
        if (!wasAuto && !inGrace) {
            emit m_coreController->m_pageController->showErrorMessage(errorCode);
        }
        m_coreController->m_connectionController->setConnectionState(Vpn::ConnectionState::Disconnected);
    });

    connect(m_coreController->m_subscriptionUiController, &SubscriptionUiController::errorOccurred, m_coreController->m_pageController,
            qOverload<ErrorCode>(&PageController::showErrorMessage));

    connect(m_coreController->m_settingsUiController, &SettingsUiController::errorOccurred, m_coreController->m_pageController,
            qOverload<ErrorCode>(&PageController::showErrorMessage));
}

void CoreSignalHandlers::initSettingsSplitTunnelingHandler()
{
    connect(m_coreController->m_settingsController, &SettingsController::siteSplitTunnelingRouteModeChanged, this, [this](RouteMode mode) {
        m_coreController->m_ipSplitTunnelingController->setRouteMode(mode);
    });
    connect(m_coreController->m_settingsController, &SettingsController::siteSplitTunnelingToggled, this, [this](bool enabled) {
        m_coreController->m_ipSplitTunnelingController->toggleSplitTunneling(enabled);
    });
    connect(m_coreController->m_settingsController, &SettingsController::appSplitTunnelingRouteModeChanged, this, [this](AppsRouteMode mode) {
        m_coreController->m_appSplitTunnelingController->setRouteMode(mode);
    });
    connect(m_coreController->m_settingsController, &SettingsController::appSplitTunnelingToggled, this, [this](bool enabled) {
        m_coreController->m_appSplitTunnelingController->toggleSplitTunneling(enabled);
    });
    connect(m_coreController->m_settingsController, &SettingsController::appSplitTunnelingClearAppsList, this, [this]() {
        m_coreController->m_appSplitTunnelingController->clearAppsList();
    });
}

void CoreSignalHandlers::initInstallControllerHandler()
{
    connect(m_coreController->m_installController, &InstallController::serverIsBusy, m_coreController->m_installUiController, &InstallUiController::serverIsBusy);
    connect(m_coreController->m_installUiController, &InstallUiController::cancelInstallation, m_coreController->m_installController, &InstallController::cancelInstallation);
    connect(m_coreController->m_serversUiController, &ServersUiController::processedServerIdChanged,
        m_coreController->m_installUiController, [this](const QString &serverId) {
        if (!serverId.isEmpty()) {
            m_coreController->m_installUiController->clearProcessedServerCredentials();
        }
    });
}

void CoreSignalHandlers::initExportControllerHandler()
{
    connect(m_coreController->m_exportController, &ExportController::appendClientRequested, this,
            [this](const QString &serverId, const QString &clientId, const QString &clientName, DockerContainer container) {
                m_coreController->m_usersController->appendClient(serverId, clientId, clientName, container);
            });
    connect(m_coreController->m_exportController, &ExportController::updateClientsRequested, this,
            [this](const QString &serverId, DockerContainer container) {
                m_coreController->m_usersController->updateClients(serverId, container);
            });
    connect(m_coreController->m_exportController, &ExportController::revokeClientRequested, this,
            [this](const QString &serverId, int row, DockerContainer container) {
                m_coreController->m_usersController->revokeClient(serverId, row, container);
            });
    connect(m_coreController->m_exportController, &ExportController::renameClientRequested, this,
            [this](const QString &serverId, int row, const QString &clientName, DockerContainer container) {
                m_coreController->m_usersController->renameClient(serverId, row, clientName, container);
            });
}

void CoreSignalHandlers::initImportControllerHandler()
{
    connect(m_coreController->m_importCoreController, &ImportController::importFinished, this, [this]() {
        if (m_coreController->m_connectionUiController->isConnected()) {
            return;
        }

        const int newServerIndex = m_coreController->m_serversController->getServersCount() - 1;
        const QString serverId = m_coreController->m_serversController->getServerId(newServerIndex);
        if (!serverId.isEmpty()) {
            m_coreController->m_serversController->setDefaultServer(serverId);
        }
        if (m_coreController->m_serversUiController) {
            m_coreController->m_serversUiController->setProcessedServerId(serverId);
        }
    });
}

void CoreSignalHandlers::initApiCountryModelUpdateHandler()
{
    connect(m_coreController->m_serversUiController, &ServersUiController::updateApiCountryModel, this, [this]() {
        const QString processedServerId = m_coreController->m_serversUiController->getProcessedServerId();
        if (processedServerId.isEmpty()) {
            return;
        }

        const auto apiV2 = m_coreController->m_serversRepository->apiV2Config(processedServerId);
        if (!apiV2.has_value()) {
            return;
        }

        m_coreController->m_apiCountryModel->updateModel(apiV2->apiConfig.availableCountries,
                                                           apiV2->apiConfig.serverCountryCode);
    });
}

void CoreSignalHandlers::initSubscriptionRefreshHandler()
{
    connect(m_coreController->m_subscriptionUiController, &SubscriptionUiController::subscriptionRefreshNeeded, this, [this]() {
        const QString defaultServerId = m_coreController->m_serversController->getDefaultServerId();
        if (!defaultServerId.isEmpty()) {
            m_coreController->m_subscriptionUiController->getAccountInfo(defaultServerId, false);
        }
    });
}

void CoreSignalHandlers::initAdminConfigRevokedHandler()
{
    connect(m_coreController->m_installController, &InstallController::clientRevocationRequested, this,
            [this](const QString &serverId, const ContainerConfig &containerConfig, DockerContainer container) {
                m_coreController->m_usersController->revokeClient(serverId, containerConfig, container);
            });

    connect(m_coreController->m_installController, &InstallController::clientAppendRequested, this,
            [this](const QString &serverId, const QString &clientId, const QString &clientName, DockerContainer container) {
                m_coreController->m_usersController->appendClient(serverId, clientId, clientName, container);
            });

    connect(m_coreController->m_usersController, &UsersController::adminConfigRevoked, m_coreController->m_installController,
            &InstallController::clearCachedProfile);
}

void CoreSignalHandlers::initPassphraseRequestHandler()
{
    connect(m_coreController->m_installUiController, &InstallUiController::passphraseRequestStarted, m_coreController->m_pageController,
            &PageController::showPassphraseRequestDrawer);
    connect(m_coreController->m_pageController, &PageController::passphraseRequestDrawerClosed, m_coreController->m_installUiController,
            &InstallUiController::setEncryptedPassphrase);
}

void CoreSignalHandlers::initTranslationsUpdatedHandler()
{
    connect(m_coreController->m_languageUiController, &LanguageUiController::updateTranslations, m_coreController, &CoreController::updateTranslator);
    connect(m_coreController, &CoreController::translationsUpdated, m_coreController->m_languageUiController, &LanguageUiController::translationsUpdated);
    connect(m_coreController, &CoreController::translationsUpdated, m_coreController->m_connectionUiController, &ConnectionUiController::onTranslationsUpdated);
}

void CoreSignalHandlers::initLanguageHandler()
{
    connect(m_coreController->m_appSettingsRepository, &SecureAppSettingsRepository::appLanguageChanged, m_coreController->m_languageUiController, &LanguageUiController::onAppLanguageChanged);
    connect(m_coreController->m_settingsUiController, &SettingsUiController::resetLanguageToSystem, m_coreController->m_languageUiController, [this]() {
        m_coreController->m_languageUiController->changeLanguage(m_coreController->m_languageUiController->getSystemLanguageEnum());
    });
    connect(m_coreController->m_settingsUiController, &SettingsUiController::appLanguageChanged, m_coreController->m_languageUiController, [this]() {
        m_coreController->m_languageUiController->onAppLanguageChanged(m_coreController->m_settingsController->getAppLanguage());
    });
}

void CoreSignalHandlers::initAmneziaDnsToggledHandler()
{
    connect(m_coreController->m_appSettingsRepository, &SecureAppSettingsRepository::useAmneziaDnsChanged, m_coreController->m_serversUiController, &ServersUiController::updateModel);
}

void CoreSignalHandlers::initServersModelUpdateHandler()
{
    connect(m_coreController->m_serversRepository, &SecureServersRepository::serverAdded,
            m_coreController->m_serversUiController, &ServersUiController::updateModel);
    connect(m_coreController->m_serversRepository, &SecureServersRepository::serverEdited,
            m_coreController->m_serversUiController, &ServersUiController::updateModel);
    connect(m_coreController->m_serversRepository, &SecureServersRepository::serverRemoved,
            m_coreController->m_serversUiController, &ServersUiController::updateModel);
    connect(m_coreController->m_serversRepository, &SecureServersRepository::defaultServerChanged,
            m_coreController->m_serversUiController, &ServersUiController::onDefaultServerChanged);

    connect(m_coreController->m_serversRepository, &SecureServersRepository::serverAdded, this,
            [this](const QString &serverId) {
                if (m_coreController->m_serversRepository->apiV2Config(serverId).has_value()) {
                    m_coreController->m_apiNewsUiController->fetchNews(false);
                }
            });

    connect(m_coreController->m_settingsUiController, &SettingsUiController::restoreBackupFinished, this, [this]() {
        m_coreController->m_serversUiController->updateModel();
        if (m_coreController->m_serversUiController->hasServersFromGatewayApi()) {
            m_coreController->m_apiNewsUiController->fetchNews(false);
        }
    });
}

void CoreSignalHandlers::initClientManagementModelUpdateHandler()
{
    connect(m_coreController->m_usersController, &UsersController::clientsUpdated,
            m_coreController->m_clientManagementModel, &ClientManagementModel::updateModel);
    connect(m_coreController->m_usersController, &UsersController::clientRenamed,
            m_coreController->m_clientManagementModel, &ClientManagementModel::updateClientName);
}

void CoreSignalHandlers::initSitesModelUpdateHandler()
{
    connect(m_coreController->m_appSettingsRepository, &SecureAppSettingsRepository::sitesChanged, m_coreController->m_ipSplitTunnelingUiController, &IpSplitTunnelingUiController::updateModel);
    connect(m_coreController->m_appSettingsRepository, &SecureAppSettingsRepository::sitesSplitTunnelingEnabledChanged, m_coreController->m_ipSplitTunnelingUiController, &IpSplitTunnelingUiController::updateModel);
    connect(m_coreController->m_appSettingsRepository, &SecureAppSettingsRepository::routeModeChanged, m_coreController->m_ipSplitTunnelingUiController, &IpSplitTunnelingUiController::updateModel);
}

void CoreSignalHandlers::initAllowedDnsModelUpdateHandler()
{
    connect(m_coreController->m_appSettingsRepository, &SecureAppSettingsRepository::allowedDnsServersChanged, m_coreController->m_allowedDnsUiController, &AllowedDnsUiController::updateModel);
}

void CoreSignalHandlers::initAppSplitTunnelingModelUpdateHandler()
{
    connect(m_coreController->m_appSettingsRepository, &SecureAppSettingsRepository::appsChanged, m_coreController->m_appSplitTunnelingUiController, &AppSplitTunnelingUiController::updateModel);
    connect(m_coreController->m_appSettingsRepository, &SecureAppSettingsRepository::appsSplitTunnelingEnabledChanged, m_coreController->m_appSplitTunnelingUiController, &AppSplitTunnelingUiController::updateModel);
    connect(m_coreController->m_appSettingsRepository, &SecureAppSettingsRepository::appsRouteModeChanged, m_coreController->m_appSplitTunnelingUiController, &AppSplitTunnelingUiController::updateModel);
}

// 29.12.2026: сигнал prepareConfig в приложении больше никто не испускает — переключатель подключения ведёт
// оркестратор (CoreController::onUserConnectRequested). Цепочка ниже осталась от прежнего пути и не запускается.
void CoreSignalHandlers::initPrepareConfigHandler()
{
    connect(m_coreController->m_connectionUiController, &ConnectionUiController::prepareConfig, this, [this]() {
        m_coreController->m_connectionController->setConnectionState(Vpn::ConnectionState::Preparing);

        const QString serverId = m_coreController->m_serversController->getDefaultServerId();
        if (serverId.isEmpty()) {
            m_coreController->m_connectionController->setConnectionState(Vpn::ConnectionState::Disconnected);
            return;
        }

        const serverConfigUtils::ConfigType kind = m_coreController->m_serversRepository->serverKind(serverId);

        if (serverConfigUtils::isApiV2Subscription(kind) || serverConfigUtils::isLegacyApiSubscription(kind)) {
            m_coreController->m_subscriptionUiController->validateConfig();
        } else {
            m_coreController->m_installUiController->validateConfig();
        }
    });

    connect(m_coreController->m_subscriptionUiController, &SubscriptionUiController::configValidated, this, [this](bool isValid) {
        if (!isValid) {
            m_coreController->m_connectionController->setConnectionState(Vpn::ConnectionState::Disconnected);
            return;
        }

        m_coreController->m_connectionUiController->openConnection();
    });

    connect(m_coreController->m_installUiController, &InstallUiController::configValidated, this, [this](bool isValid) {
        if (!isValid) {
            m_coreController->m_connectionController->setConnectionState(Vpn::ConnectionState::Disconnected);
            return;
        }

        m_coreController->m_connectionUiController->openConnection();
    });
}

void CoreSignalHandlers::initUnsupportedConnectDrawerHandler()
{
    connect(m_coreController->m_subscriptionUiController, &SubscriptionUiController::unsupportedConnectDrawerRequested,
            m_coreController->m_pageController, &PageController::unsupportedConnectDrawerRequested);

    connect(m_coreController->m_connectionUiController, &ConnectionUiController::unsupportedConnectDrawerRequested,
            m_coreController->m_pageController, &PageController::unsupportedConnectDrawerRequested);
}

void CoreSignalHandlers::initStrictKillSwitchHandler()
{
    connect(m_coreController->m_settingsUiController, &SettingsUiController::strictKillSwitchEnabledChanged, m_coreController->m_connectionController,
            &ConnectionController::onKillSwitchModeChanged);
}

void CoreSignalHandlers::initAndroidSettingsHandler()
{
#ifdef Q_OS_ANDROID
    connect(m_coreController->m_appSettingsRepository, &SecureAppSettingsRepository::saveLogsChanged, AndroidController::instance(), &AndroidController::setSaveLogs);
    connect(m_coreController->m_appSettingsRepository, &SecureAppSettingsRepository::screenshotsEnabledChanged, AndroidController::instance(), &AndroidController::setScreenshotsEnabled);
    connect(m_coreController->m_serversRepository, &SecureServersRepository::serverRemoved, this,
            [](const QString &/*serverId*/, int removedIndex) {
                AndroidController::instance()->resetLastServer(removedIndex);
            });
    connect(m_coreController->m_appSettingsRepository, &SecureAppSettingsRepository::settingsCleared, []() { AndroidController::instance()->resetLastServer(-1); });
#endif
}

void CoreSignalHandlers::initAndroidConnectionHandler()
{
#ifdef Q_OS_ANDROID
    connect(AndroidController::instance(), &AndroidController::initConnectionState, this, [this](Vpn::ConnectionState state) {
        m_coreController->m_connectionUiController->onConnectionStateChanged(state);
        m_coreController->m_connectionController->restoreConnection();
    });
    // 29.12.2026: окно вернулось на экран и спросило у службы состояние (AmneziaActivity.onStart). Ответ сверяется с
    // состоянием окна, но только когда окно не посреди своего перехода.
    //  - Служба работает, а окно «не подключено»: служба поднята без окна (кнопка «Подключить» в уведомлении), и её
    //    события в окне принять некому. Связь восстанавливается так же, как при запуске приложения.
    //  - Служба не работает, а окно «подключено»: событие об отключении до окна не дошло. Окно переходит в «отключено»
    //    тем же сигналом, что и при событии службы, но без ухода на запасной протокол: причина отключения неизвестна
    //    (это могло быть и «Отключить» в уведомлении), поэтому поднимать VPN заново здесь нельзя.
    connect(AndroidController::instance(), &AndroidController::statusResynced, this, [this](Vpn::ConnectionState state) {
        auto *connectionUi = m_coreController->m_connectionUiController;
        if (connectionUi->isConnectionInProgress()) {
            return;
        }
        const bool serviceActive = state == Vpn::ConnectionState::Connecting || state == Vpn::ConnectionState::Connected
                || state == Vpn::ConnectionState::Reconnecting;
        const bool serviceIdle = state == Vpn::ConnectionState::Disconnected || state == Vpn::ConnectionState::Unknown;
        if (serviceActive && !connectionUi->isConnected()) {
            qInfo() << "Android: служба работает без участия окна, состояние окна восстановлено";
            connectionUi->onConnectionStateChanged(state);
            m_coreController->m_connectionController->restoreConnection();
        } else if (serviceIdle && connectionUi->isConnected()) {
            qInfo() << "Android: служба не работает, а окно показывало «подключено» — состояние окна исправлено";
            m_coreController->m_awgTunnelWasUp = false;   // это не обрыв рабочего туннеля: на запасной протокол не уходим
            emit AndroidController::instance()->connectionStateChanged(Vpn::ConnectionState::Disconnected);
        }
    });
    connect(AndroidController::instance(), &AndroidController::importConfigFromOutside, this, [this](QString data) {
        emit m_coreController->m_pageController->goToPageHome();
        m_coreController->m_importController->extractConfigFromData(data);
        data.clear();
        emit m_coreController->m_pageController->goToPageViewConfig();
    });
    // NvoVPN deep-link (nvovpn://login?code=...) из браузера → вход по коду.
    connect(AndroidController::instance(), &AndroidController::deepLinkReceived, this, [this](const QString &url) {
        if (m_coreController->m_nvoApiController) {
            m_coreController->m_nvoApiController->handleDeepLink(url);
        }
    });
#endif
}

void CoreSignalHandlers::initIosImportHandler()
{
#ifdef Q_OS_IOS
    connect(IosController::Instance(), &IosController::importConfigFromOutside, this, [this](QString data) {
        emit m_coreController->m_pageController->goToPageHome();
        m_coreController->m_importController->extractConfigFromData(data);
        emit m_coreController->m_pageController->goToPageViewConfig();
    });
    connect(IosController::Instance(), &IosController::importBackupFromOutside, this, [this](QString filePath) {
        emit m_coreController->m_pageController->goToPageHome();
        m_coreController->m_pageController->goToPageSettingsBackup();
        emit m_coreController->m_settingsUiController->importBackupFromOutside(filePath);
    });
#endif
}

void CoreSignalHandlers::initIosSettingsHandler()
{
#ifdef Q_OS_IOS
    connect(m_coreController->m_appSettingsRepository, &SecureAppSettingsRepository::screenshotsEnabledChanged, [](bool enabled) { NvoVPN::toggleScreenshots(enabled); });
#endif
}

void CoreSignalHandlers::initNotificationHandler()
{
#if !defined(Q_OS_ANDROID) && !defined(Q_OS_IOS)
    m_coreController->m_notificationHandler = NotificationHandler::create(m_coreController);

    connect(m_coreController->m_connectionController, &ConnectionController::connectionStateChanged, m_coreController->m_notificationHandler,
            &NotificationHandler::setConnectionState);

    connect(m_coreController->m_notificationHandler, &NotificationHandler::raiseRequested, m_coreController->m_pageController, &PageController::raiseMainWindow);
    // 29.12.2026: «Connect» из трея — просьба человека подключить, и ведёт её оркестратор, как нажатие главной
    // кнопки: конфигурацию выдаёт сервер. Раньше пункт напрямую поднимал конфигурацию, сохранённую при прошлом
    // подключении: без путей сервера, без сторожей и без событий, в том числе пока шёл запрос к серверу.
    connect(m_coreController->m_notificationHandler, &NotificationHandler::connectRequested, m_coreController->m_connectionUiController,
            &ConnectionUiController::requestConnectionByUser);
    // 21.12.2026: «Disconnect» из трея — такое же осознанное отключение, как кнопка в окне. Шло без
    // отметки: рабочий AmneziaWG после него считался оборвавшимся (ложные tunnel_dead и switch, уход на VLESS),
    // а в паузе перебора путей отключение не отменяло подъём следующего пути.
    connect(m_coreController->m_notificationHandler, &NotificationHandler::disconnectRequested, m_coreController->m_connectionUiController,
            &ConnectionUiController::closeConnectionByUser);
    connect(m_coreController, &CoreController::translationsUpdated, m_coreController->m_notificationHandler, &NotificationHandler::onTranslationsUpdated);

    auto* trayHandler = qobject_cast<SystemTrayNotificationHandler*>(m_coreController->m_notificationHandler);
    connect(m_coreController, &CoreController::websiteUrlChanged, trayHandler, &SystemTrayNotificationHandler::updateWebsiteUrl);
#endif    
}

void CoreSignalHandlers::initUpdateFoundHandler()
{
    // NvoVPN 16.09.2026: на iOS/Android новости не запрашиваются, поэтому проверку обновлений запускаем сами через
    // несколько секунд после старта. Источник — наш appcast (App Store / Google Play в поле store_url); окно то же,
    // что на десктопе (ChangelogDrawer), кнопка «Update» открывает магазин. Иначе люди на старой версии не знали,
    // что есть обновление (владелец, 16.09).
    // 01.10.2026 (аудит D-1): на десктопе проверка висела на fetchNewsFinished — новости запрашиваются только для
    // серверов Amnezia-шлюза, которых у NvoVPN нет, поэтому с Windows/macOS к appcast не было ни одного запроса.
    // Теперь тот же таймер на всех платформах.
    // 29.12.2026: проверка была одна за запуск приложения — кто держит его открытым сутками, об обновлении не узнавал
    // до перезапуска. Первую проверку (те же 8 секунд после старта), повторные и момент показа окна теперь ведёт
    // UpdatePromptScheduler; правила описаны в его заголовке. Кнопка «Проверить обновления» работает как раньше.
    auto *updateUi = m_coreController->m_updateUiController;
    auto *scheduler = new UpdatePromptScheduler(this);

    connect(scheduler, &UpdatePromptScheduler::checkRequested, updateUi, &UpdateUiController::checkForUpdates);
    connect(updateUi, &UpdateUiController::updateCheckFinished, scheduler,
            [scheduler, updateUi](bool found, bool manual, const QString &error) {
                scheduler->onCheckFinished(found, manual, error, updateUi->getVersion());
            });
    connect(scheduler, &UpdatePromptScheduler::promptRequested, this,
            [this]() { emit m_coreController->m_pageController->showChangelogDrawer(); });

    // Подключение. Переходные состояния слоя — уровень: пока они длятся, окно ждёт. Нажатие кнопки подключения и
    // начало или конец запроса к серверу — события: после них тишина отсчитывается заново. Признак «занято» уровнем
    // не считается намеренно: застрявший признак запер бы окно навсегда.
    auto *connectionUi = m_coreController->m_connectionUiController;
    connect(connectionUi, &ConnectionUiController::connectionStateChanged, scheduler,
            [scheduler, connectionUi]() { scheduler->setConnectionInProgress(connectionUi->isConnectionInProgress()); });
    scheduler->setConnectionInProgress(connectionUi->isConnectionInProgress());
    connect(m_coreController->m_nvoApiController, &NvoApiController::connectGenerationChanged, scheduler,
            &UpdatePromptScheduler::noteConnectionActivity);
    connect(m_coreController->m_nvoApiController, &NvoApiController::busyChanged, scheduler,
            &UpdatePromptScheduler::noteConnectionActivity);

    // Приложение на экране. На телефоне достаточно того, что приложение активно. На компьютере этого мало:
    // приложение активно и пока открыто меню значка в трее, а на macOS — и при закрытом главном окне. Поэтому
    // там нужно ещё, чтобы главное окно было показано и ввод был именно в нём. Окно обновления, открытое в свёрнутом
    // приложении, никто не увидит, а DrawerType2 закроет его при следующей смене состояния приложения.
#if defined(Q_OS_ANDROID) || defined(Q_OS_IOS)
    const auto refreshAppVisible = [scheduler]() {
        scheduler->setAppVisible(QGuiApplication::applicationState() == Qt::ApplicationActive);
    };
#else
    QQmlApplicationEngine *engine = m_coreController->m_engine;
    const auto refreshAppVisible = [engine, scheduler]() {
        const QWindow *mainWindow = engine ? qobject_cast<QWindow *>(engine->rootObjects().value(0)) : nullptr;
        scheduler->setAppVisible(QGuiApplication::applicationState() == Qt::ApplicationActive && mainWindow
                                 && mainWindow->isVisible() && QGuiApplication::focusWindow() == mainWindow);
    };
    // Главное окно создаётся позже этих обработчиков. За его показом и скрытием следим отдельно: не каждая
    // платформа снимает ввод со скрытого окна.
    const auto watchMainWindow = [scheduler, refreshAppVisible](QObject *object) {
        if (auto *window = qobject_cast<QWindow *>(object)) {
            QObject::connect(window, &QWindow::visibleChanged, scheduler, refreshAppVisible);
            refreshAppVisible();
        }
    };
    if (engine) {
        connect(engine, &QQmlApplicationEngine::objectCreated, scheduler, watchMainWindow);
        watchMainWindow(engine->rootObjects().value(0));
    }
#endif
    connect(qGuiApp, &QGuiApplication::applicationStateChanged, scheduler, refreshAppVisible);
    connect(qGuiApp, &QGuiApplication::focusWindowChanged, scheduler, refreshAppVisible);
    refreshAppVisible();

    if (UpdateController::hasUpdateChannel()) {
        scheduler->start();
    }

    // Запись об обновлении в списке новостей появляется сразу, как версия найдена; окно показывает планировщик.
    connect(updateUi, &UpdateUiController::updateFound, this, [this]() {
        const QString version = m_coreController->m_updateUiController->getVersion();
        const QString updateId = version.isEmpty() ? QStringLiteral("update") : QStringLiteral("update-%1").arg(version);
        m_coreController->m_newsModel->setUpdateNotification(
                updateId, m_coreController->m_updateUiController->getHeaderText(), m_coreController->m_updateUiController->getChangelogText());
    });
    // В новостях не больше одной записи об обновлении, и только о версии, которая сейчас в канале и новее
    // установленной: найдена другая версия — запись заменяется (setUpdateNotification), удачная проверка новой версии
    // не нашла (выпуск откатили) — запись снимается. После неудачной проверки (сервер не ответил) запись остаётся.
    connect(updateUi, &UpdateUiController::updateCheckFinished, this, [this](bool found, bool, const QString &error) {
        if (!found && error.isEmpty()) {
            m_coreController->m_newsModel->clearUpdateNotification();
        }
    });
}

