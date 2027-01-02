#ifndef CORECONTROLLER_H
#define CORECONTROLLER_H

#include <QDateTime>
#include <QElapsedTimer>
#include <QObject>
#include <QQmlContext>
#include <QThread>
#include <QTimer>

#if !defined(Q_OS_ANDROID) && !defined(Q_OS_IOS)
    #include "ui/utils/systemTrayNotificationHandler.h"
#endif

#include "ui/controllers/api/subscriptionUiController.h"
#include "ui/controllers/api/apiNewsUiController.h"
#include "ui/controllers/api/nvoApiController.h"
#include "ui/controllers/api/sessionSentinel.h"
#ifdef AMNEZIA_DESKTOP
#include "ui/controllers/api/reconnectHandshakeWatch.h"
#endif
#include "ui/controllers/appSplitTunnelingUiController.h"
#include "ui/controllers/allowedDnsUiController.h"
#include "ui/controllers/connectionUiController.h"
#include "ui/controllers/selfhosted/exportUiController.h"
#include "core/controllers/selfhosted/exportController.h"
#include "ui/controllers/qml/focusController.h"
#include "ui/controllers/importUiController.h"
#include "core/controllers/selfhosted/importController.h"
#include "ui/controllers/selfhosted/installUiController.h"
#include "ui/controllers/qml/pageController.h"
#include "ui/controllers/settingsUiController.h"
#include "ui/controllers/serversUiController.h"
#include "ui/controllers/ipSplitTunnelingUiController.h"
#include "ui/controllers/systemController.h"
#include "ui/controllers/languageUiController.h"
#include "ui/controllers/updateUiController.h"
#include "ui/controllers/api/servicesCatalogUiController.h"
#include "ui/controllers/networkReachabilityController.h"

#include "core/controllers/serversController.h"
#include "core/controllers/selfhosted/usersController.h"
#include "core/controllers/appSplitTunnelingController.h"
#include "core/controllers/ipSplitTunnelingController.h"
#include "core/controllers/allowedDnsController.h"
#include "core/controllers/api/servicesCatalogController.h"
#include "core/controllers/api/subscriptionController.h"
#include "core/controllers/api/newsController.h"
#include "core/controllers/selfhosted/installController.h"
#include "core/controllers/settingsController.h"
#include "core/controllers/connectionController.h"
#include "core/controllers/updateController.h"

#include "core/repositories/secureServersRepository.h"
#include "core/repositories/secureAppSettingsRepository.h"
#include "secureQSettings.h"

#include "ui/models/allowedDnsModel.h"
#include "ui/models/containersModel.h"
#include "ui/models/languageModel.h"
#ifdef Q_OS_WINDOWS
    #include "ui/models/protocols/ikev2ConfigModel.h"
#endif
#include "ui/models/api/apiAccountInfoModel.h"
#include "ui/models/api/apiBenefitsModel.h"
#include "ui/models/api/apiCountryModel.h"
#include "ui/models/api/apiDevicesModel.h"
#include "ui/models/api/apiServicesModel.h"
#include "ui/models/api/apiSubscriptionPlansModel.h"
#include "ui/models/api/nvoServersModel.h"
#include "ui/models/appSplitTunnelingModel.h"
#include "ui/models/clientManagementModel.h"
#include "ui/models/protocols/awgConfigModel.h"
#include "ui/models/protocols/openvpnConfigModel.h"
#include "ui/models/protocols/wireguardConfigModel.h"
#include "ui/models/protocols/xrayConfigModel.h"
#include "ui/models/protocols/xrayConfigSnapshotsModel.h"
#include "ui/models/protocolsModel.h"
#include "ui/models/services/torConfigModel.h"
#include "ui/models/serversModel.h"
#include "ui/models/services/sftpConfigModel.h"
#include "ui/models/services/socks5ProxyConfigModel.h"
#include "ui/models/services/mtProxyConfigModel.h"
#include "ui/models/services/telemtConfigModel.h"

#include "ui/models/ipSplitTunnelingModel.h"
#include "ui/models/newsModel.h"

#if !defined(Q_OS_ANDROID) && !defined(Q_OS_IOS)
    #include "ui/utils/notificationHandler.h"
#endif

class CoreSignalHandlers;

class CoreController : public QObject
{
    Q_OBJECT
    friend class CoreSignalHandlers;

public:
    explicit CoreController(const QSharedPointer<VpnConnection> &vpnConnection, SecureQSettings* settings,
                            QQmlApplicationEngine *engine, QObject *parent = nullptr);

    PageController* pageController() const;
    void setQmlRoot();

    void openConnectionByIndex(int serverIndex);
    void importConfigFromData(const QString &data);
    void updateTranslator(const QLocale &locale);

signals:
    void translationsUpdated();
    void websiteUrlChanged(const QString &newUrl);

protected:
    SecureServersRepository* serversRepositoryProtected() const { return m_serversRepository; }
    SecureAppSettingsRepository* appSettingsRepositoryProtected() const { return m_appSettingsRepository; }
    ServersModel* serversModelProtected() const { return m_serversModel; }
    ContainersModel* containersModelProtected() const { return m_containersModel; }
    ApiServicesModel* apiServicesModelProtected() const { return m_apiServicesModel; }
    NewsModel* newsModelProtected() const { return m_newsModel; }
    AllowedDnsModel* allowedDnsModelProtected() const { return m_allowedDnsModel; }
    AppSplitTunnelingModel* appSplitTunnelingModelProtected() const { return m_appSplitTunnelingModel; }
    IpSplitTunnelingModel* ipSplitTunnelingModelProtected() const { return m_ipSplitTunnelingModel; }
    LanguageModel* languageModelProtected() const { return m_languageModel; }

    InstallUiController* installUiControllerProtected() const { return m_installUiController; }
    ImportController* importCoreControllerProtected() const { return m_importCoreController; }
    ExportController* exportControllerProtected() const { return m_exportController; }
    InstallController* installControllerProtected() const { return m_installController; }
    ServersController* serversControllerProtected() const { return m_serversController; }
    SettingsUiController* settingsUiControllerProtected() const { return m_settingsUiController; }
    SettingsController* settingsControllerProtected() const { return m_settingsController; }
    AllowedDnsUiController* allowedDnsUiControllerProtected() const { return m_allowedDnsUiController; }
    AllowedDnsController* allowedDnsControllerProtected() const { return m_allowedDnsController; }
    LanguageUiController* languageUiControllerProtected() const { return m_languageUiController; }
    IpSplitTunnelingController* ipSplitTunnelingControllerProtected() const { return m_ipSplitTunnelingController; }
    IpSplitTunnelingUiController* ipSplitTunnelingUiControllerProtected() const { return m_ipSplitTunnelingUiController; }
    AppSplitTunnelingController* appSplitTunnelingControllerProtected() const { return m_appSplitTunnelingController; }
    AppSplitTunnelingUiController* appSplitTunnelingUiControllerProtected() const { return m_appSplitTunnelingUiController; }
    ServersUiController* serversUiControllerProtected() const { return m_serversUiController; }
    ServicesCatalogUiController* servicesCatalogUiControllerProtected() const { return m_servicesCatalogUiController; }
    ApiNewsUiController* apiNewsUiControllerProtected() const { return m_apiNewsUiController; }

private:
    void initRepositories();
    void initCoreControllers();
    void initModels();
    void initControllers();
    void initAndroidController();
    void initAppleController();
    void initLogging();
    void initSignalHandlers();
    void setQmlContextProperty(const QString &name, QObject *value);

    QQmlApplicationEngine *m_engine {}; // TODO use parent child system here?
    SecureQSettings* m_settings;
    QSharedPointer<VpnConnection> m_vpnConnection;
    QTranslator* m_translator;

    SecureServersRepository* m_serversRepository;
    SecureAppSettingsRepository* m_appSettingsRepository;

#if !defined(Q_OS_ANDROID) && !defined(Q_OS_IOS)
    NotificationHandler* m_notificationHandler;
#endif

    QMetaObject::Connection m_reloadConfigErrorOccurredConnection;

    ConnectionUiController* m_connectionUiController;
    FocusController* m_focusController;
    PageController* m_pageController;
    InstallUiController* m_installUiController;
    ImportUiController* m_importController;
    ImportController* m_importCoreController;
    ExportUiController* m_exportUiController;
    SettingsUiController* m_settingsUiController;
    ServersUiController* m_serversUiController;
    IpSplitTunnelingUiController* m_ipSplitTunnelingUiController;
    SystemController* m_systemController;
    NetworkReachabilityController* m_networkReachabilityController;
    AppSplitTunnelingUiController* m_appSplitTunnelingUiController;
    AllowedDnsUiController* m_allowedDnsUiController;
    LanguageUiController* m_languageUiController;
    UpdateUiController* m_updateUiController;

    SubscriptionUiController* m_subscriptionUiController;
    ApiNewsUiController* m_apiNewsUiController;
    NvoApiController* m_nvoApiController;
    
    ServicesCatalogUiController* m_servicesCatalogUiController;

    ServersController* m_serversController;
    UsersController* m_usersController;
    AppSplitTunnelingController* m_appSplitTunnelingController;
    IpSplitTunnelingController* m_ipSplitTunnelingController;
    AllowedDnsController* m_allowedDnsController;
    ServicesCatalogController* m_servicesCatalogController;
    SubscriptionController* m_subscriptionController;
    NewsController* m_newsController;
    UpdateController* m_updateController;
    InstallController* m_installController;
    ExportController* m_exportController;
    ConnectionController* m_connectionController;
    SettingsController* m_settingsController;

    ContainersModel* m_containersModel;
    ContainersModel* m_defaultServerContainersModel;
    ServersModel* m_serversModel;
    LanguageModel* m_languageModel;
    ProtocolsModel* m_protocolsModel;
    IpSplitTunnelingModel* m_ipSplitTunnelingModel;
    NewsModel* m_newsModel;
    AllowedDnsModel* m_allowedDnsModel;
    AppSplitTunnelingModel* m_appSplitTunnelingModel;
    ClientManagementModel* m_clientManagementModel;

    ApiServicesModel* m_apiServicesModel;
    ApiSubscriptionPlansModel* m_apiSubscriptionPlansModel;
    ApiBenefitsModel* m_apiBenefitsModel;
    ApiCountryModel* m_apiCountryModel;
    ApiAccountInfoModel* m_apiAccountInfoModel;
    ApiDevicesModel* m_apiDevicesModel;
    NvoServersModel* m_nvoServersModel;

    OpenVpnConfigModel* m_openVpnConfigModel;
    XrayConfigModel* m_xrayConfigModel;
    XrayConfigSnapshotsModel* m_xrayConfigSnapshotsModel;
    TorConfigModel* m_torConfigModel;
    WireGuardConfigModel* m_wireGuardConfigModel;
    AwgConfigModel* m_awgConfigModel;
#ifdef Q_OS_WINDOWS
    Ikev2ConfigModel* m_ikev2ConfigModel;
#endif
    SftpConfigModel* m_sftpConfigModel;
    Socks5ProxyConfigModel* m_socks5ConfigModel;
    MtProxyConfigModel* m_mtProxyConfigModel;
    TelemtConfigModel* m_telemtConfigModel;

    CoreSignalHandlers* m_signalHandlers;

    // Маскировка: watchdog AWG→VLESS. Если AWG не поднялся (нет handshake) за таймаут — фолбек на VLESS.
    QTimer* m_stealthWatchdog = nullptr;
    // Android: попытка AmneziaWG в режиме «авто» начата, но срок сторожа ещё не идёт — он начнётся, когда служба
    // сообщит «подключается». На остальных платформах отметка не ставится.
    bool m_awgWatchAwaitsService = false;
    // Android: срок сторожа взят из подсказки сервера (иначе — значение по умолчанию); нужно для строки журнала.
    bool m_awgWatchFromHint = false;
    // Фолбек уже запущен: туннель рвём, ждём возврата маршрута, запрос за VLESS-конфигом ещё не ушёл.
    // Флаг защищает от повторного входа (разрыв сам порождает connectionStateChanged).
    bool m_stealthFallbackPending = false;
    // Был ли поднят рабочий awg-туннель: по нему отличаем самопроизвольный обрыв связи
    // от неудавшейся попытки подключения.
    bool m_awgTunnelWasUp = false;
    // «Авто»: сколько раз подряд уходили на следующую ноду из-за мёртвого туннеля (проба не дошла).
    // Ограничение нужно, чтобы редкий ложный минус пробы (недоступен api-домен сквозь туннель)
    // не устроил бесконечную карусель серверов.
    int m_deadTunnelRetries = 0;
    QDateTime m_deadTunnelRetryAt;   // когда меняли ноду последний раз (через 5 мин счётчик забывается)
    void stopAwgWatch();        // снять сторожа рукопожатия AmneziaWG: срок и отметку ожидания службы
    // afterProbe — туннель «подключён», но проба сквозь него не прошла; иначе — вышел срок ожидания подключения.
    // Различие нужно службе Android: ей называется причина, по которой окно снимает туннель.
    void startStealthFallback(bool afterProbe = false);
    void startPathFallback();   // 11.12.2026: VLESS «подключён», данные не идут — следующий путь того же сервера
    // Туннель «подключён», а данные не идут: следующий путь, следующий сервер («Авто») либо честный статус.
    // tunnelDown — туннель уже снят (его снял сторож живости, чтобы проверить сеть): снимать и ждать маршрут не нужно.
    void handleDeadTunnel(bool tunnelDown);
    // 29.12.2026: просьба подключить не от главной кнопки (см. ConnectionUiController::userConnectRequested).
    void onUserConnectRequested(bool toggled);
    // Вторая половина того же: пути этого сервера кончились (или их нет) — следующий сервер в «Авто» либо ошибка.
    void continueDeadTunnelOnAnotherServer(bool tunnelDown);
    // Android: окно отдало перебор путей службе и ждёт исхода (см. servicePathHandover.h).
    class ServicePathHandover *m_servicePathHandover = nullptr;
    // 21.12.2026: движок сообщил об ошибке на пути VLESS. true — у сервера есть ещё пути, следующий уже поднимается,
    // ошибку человеку показывать рано; false — продолжать нечем, вызывающий сообщает об ошибке как раньше.
    bool continueAfterPathError(int errorCode);
    QElapsedTimer m_pathErrorClock;   // когда ушли к следующему пути из-за ошибки: повторный сигнал той же ошибки глотаем

    // 12.12.2026: сторож живости VLESS посреди сессии (Windows, macOS, Linux; автомат — SessionSentinel).
    SessionSentinel* m_sessionSentinel = nullptr;
#ifdef AMNEZIA_DESKTOP
    // 22.12.2026: срок на рукопожатие AmneziaWG при переподключении после сна или смены сети
    // (автомат — ReconnectHandshakeWatch, связка — initReconnectWatch()).
    ReconnectHandshakeWatch* m_reconnectWatch = nullptr;
    QString m_awgTunnelIp;   // адрес туннеля AmneziaWG из последнего ответа сервера (пусто — не известен)
    void initReconnectWatch();
    bool awgRehandshakeEligible() const;   // выполняются ли условия срока
    void feedReconnectWatch();             // сообщить автомату состояние слоя и условия
    void resumeTunnelAfterCancelledCheck(int waitedMs);   // шаг проверки отменён: не оставить туннель остановленным
#endif
    // Идёт восстановление после смерти пути при живой сети: тот же путь заново → запасные пути → следующий сервер.
    // Пока оно идёт, каждую неудачную пробу судит обычная ветка мёртвого туннеля (сеть только что проверена),
    // а не сторож.
    bool m_recoveryChain = false;
    bool m_sentinelRaising = false;   // configReady сейчас вызван самим сторожем (подъём того же пути)
    QDateTime m_lastSameRaiseAt;      // когда тот же путь последний раз поднимали заново после его смерти
    void initSessionSentinel();
    bool sessionSentinelApplies() const;
    void rearmSessionSentinel();
    void startDirectProbeWhenDown(int waitedMs);

};

#endif // CORECONTROLLER_H
