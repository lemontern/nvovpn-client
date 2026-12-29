#ifndef NVOAPICONTROLLER_H
#define NVOAPICONTROLLER_H

#include <QObject>
#include <QString>
#include <QStringList>
#include <QList>
#include <QSet>
#include <QVector>
#include <QVariantMap>
#include <QNetworkRequest>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QPair>

class QNetworkAccessManager;
class QNetworkReply;
class QJsonObject;
class QTimer;
class SecureQSettings;
class NvoServersModel;

// API-клиент NvoVPN (https://nvovpn.com/api/v1). Обычный HTTPS + Bearer-токен.
// НЕ использует gateway Amnezia (RSA+AES). Отдаёт сигналы/наполняет модели для QML.
// Готовый awg .conf приходит из POST /connect (сигнал configReady) — коннект оркеструется в CoreController.
class NvoApiController : public QObject
{
    Q_OBJECT

    Q_PROPERTY(bool isAuthenticated READ isAuthenticated NOTIFY authenticationChanged)
    Q_PROPERTY(bool isBusy READ isBusy NOTIFY busyChanged)
    // 29.12.2026: попытка подключения ждёт ответа сервера на запрос конфигурации. Туннеля в это время ещё нет;
    // по этому признаку главная кнопка принимает нажатие как отмену попытки (раньше она всё ожидание была выключена).
    Q_PROPERTY(bool connectPending READ connectPending NOTIFY connectPendingChanged)
    Q_PROPERTY(QString userName READ userName NOTIFY userChanged)
    Q_PROPERTY(QString userEmail READ userEmail NOTIFY userChanged)
    Q_PROPERTY(bool hasSubscription READ hasSubscription NOTIFY subscriptionChanged)
    Q_PROPERTY(double balance READ balance NOTIFY userChanged)
    Q_PROPERTY(QString balanceFormatted READ balanceFormatted NOTIFY userChanged)
    Q_PROPERTY(QString subscriptionPlan READ subscriptionPlan NOTIFY subscriptionChanged)
    Q_PROPERTY(QString subscriptionStatus READ subscriptionStatus NOTIFY subscriptionChanged)
    Q_PROPERTY(QString subscriptionExpiresAt READ subscriptionExpiresAt NOTIFY subscriptionChanged)
    Q_PROPERTY(int subscriptionDaysRemaining READ subscriptionDaysRemaining NOTIFY subscriptionChanged)
    // In-App Purchase (только iOS, App Store 3.1.1): цены тянутся из StoreKit.
    Q_PROPERTY(bool iapReady READ iapReady NOTIFY iapProductsUpdated)
    Q_PROPERTY(QString iapPrice1m READ iapPrice1m NOTIFY iapProductsUpdated)
    Q_PROPERTY(QString iapPrice1y READ iapPrice1y NOTIFY iapProductsUpdated)
    Q_PROPERTY(QString iapPricePerMonth1y READ iapPricePerMonth1y NOTIFY iapProductsUpdated)
    Q_PROPERTY(bool iapLoading READ iapLoading NOTIFY iapProductsUpdated)      // идёт запрос цен в StoreKit
    Q_PROPERTY(QString iapError READ iapError NOTIFY iapProductsUpdated)       // почему цены не загрузились ("" = всё хорошо)
    Q_PROPERTY(int selectedServerId READ selectedServerId WRITE setSelectedServerId NOTIFY selectedServerChanged)
    Q_PROPERTY(bool onboardingDone READ onboardingDone NOTIFY onboardingChanged)
    Q_PROPERTY(QStringList favoriteCountries READ favoriteCountries NOTIFY favoritesChanged)
    // Маскировка (VLESS/Reality stealth-фолбек): 0 = выкл, 1 = авто (при провале AWG), 2 = всегда вкл.
    Q_PROPERTY(int stealthMode READ stealthMode WRITE setStealthMode NOTIFY stealthModeChanged)
    // true когда последнее подключение подняли через VLESS (для ненавязчивого уведомления в UI).
    Q_PROPERTY(bool lastConnectViaStealth READ lastConnectViaStealth NOTIFY lastConnectViaStealthChanged)

public:
    explicit NvoApiController(SecureQSettings *settings, NvoServersModel *serversModel, QObject *parent = nullptr);

    bool isAuthenticated() const;
    bool isBusy() const;
    bool connectPending() const;
    // 29.12.2026: автоподключение при запуске — не больше одного раза за запуск приложения и никогда после того,
    // как человек в этом запуске сам остановил подключение. true — автоподключать можно, и отметка поставлена.
    // Память живёт только в процессе и в настройки не пишется. Раньше её держал главный экран, а он создаётся
    // заново при каждом возврате на вкладку: человека подключало снова, даже после нажатого им «Отключить».
    Q_INVOKABLE bool takeStartupAutoConnect();
    QString userName() const;
    QString userEmail() const;
    bool hasSubscription() const;
    double balance() const;
    QString balanceFormatted() const;
    QString subscriptionPlan() const;
    QString subscriptionStatus() const;
    QString subscriptionExpiresAt() const;
    int subscriptionDaysRemaining() const;
    bool iapReady() const;                       // цены StoreKit загружены (iOS)
    QString iapPrice1m() const;                  // отображаемая цена 1 мес ("$3.99")
    QString iapPrice1y() const;                  // отображаемая цена 1 год
    QString iapPricePerMonth1y() const;          // цена/мес для годового (для «выгоднее»)
    bool iapLoading() const;                     // запрос цен в StoreKit ещё идёт
    QString iapError() const;                    // текст причины, если цены не загрузились
    int selectedServerId() const;               // -1 = Авто (лучший сервер)
    bool onboardingDone() const;                // показан ли обучающий экран (§12.8)
    QStringList favoriteCountries() const;      // коды избранных стран (для подсветки/сортировки в UI)
    int stealthMode() const;                    // 0=выкл, 1=авто, 2=всегда (VLESS-фолбек)
    bool lastConnectViaStealth() const;         // последнее подключение — через VLESS?
    int lastConnectServerId() const;            // серверу последнего requestConfig (для фолбека)
    QString lastProtocol() const;               // "amneziawg" | "vless" последнего requestConfig
    int awgWatchdogHintMs() const;              // 07.10.2026: подсказка сервера awg_watchdog_ms из последнего /connect (0 — нет)
    // 12.12.2026: сторож живости посреди сессии (SessionSentinel; Windows, macOS, Linux)
    bool sessionProven() const;                 // с последнего нажатия «Подключить» туннель уже проходил пробу (фаза «session»)
    int sessionWatchHintS() const;              // подсказка сервера session_watch_s из последнего /connect: секунд между пробами; 0 или -1 (поля нет) — не сторожить
    bool canReconnectSamePath() const;          // есть ли что поднимать заново: VLESS и его конфигурация на руках
    // 21.12.2026: поколение попытки подключения. Меняется, когда человек нажал «Подключить» или «Отключить», вышел из
    // аккаунта или сессия истекла. Отложенные шаги восстановления запоминают его при постановке и сверяют при срабатывании.
    int connectGeneration() const;

public slots:
    void setOnboardingDone();
    void login(const QString &email, const QString &password);
    void loginByCode(const QString &code);
    void logout();
    void refreshServers();
    void refreshUser();
    void requestConfig(int serverId, const QString &protocol = QStringLiteral("amneziawg")); // POST /connect → сигнал configReady
    void connectToSelected();                   // выбранный сервер или Авто → requestConfig
    void cancelConnectAttempt();                // 21.12.2026: человек отключился сам — незавершённая попытка и перебор отменяются
    void connectToSelectedAuto();               // то же, но помечает попытку как АВТО-коннект при старте (ошибку не показываем)
    bool takeAutoConnectFlag();                 // была ли текущая попытка авто-коннектом (возвращает и СБРАСЫВАЕТ флаг)
    void clearAutoConnectFlag();                // сбросить флаг (напр. при успешном подключении)
    void notifyConnected();                     // успешный коннект: снять метку провала awg (адаптивный выбор)
    void noteTunnelState(bool up);              // 21.12.2026: поднят ли туннель — под ним базы API не опрашиваются
    void noteProtoSwitching();                  // §5.7: служба начала перерейс — оркестратор молчит
    void noteProtoSwitched(const QString &path, int serverId); // §5.7: перерейс удался (vless-direct|vless-cdn)
    void noteProtoSwitchFailed();               // 29.12.2026: перебор в службе кончился ничем либо окно перестало его ждать
    bool serviceSwitching() const;              // §5.7: идёт перерейс в службе
    bool serviceHasOtherPaths() const;          // 29.12.2026: у службы Android есть другие пути этого сервера, кроме текущего
    bool preferCdn(int serverId) const;         // §5.7: липкая память «здесь работает только CDN» (14 дней)
    bool inStartupGrace() const;                // идёт ли окно тишины после запуска (ошибки коннекта гасим диалогом)
    void setSelectedServerId(int serverId);
    void setStealthMode(int mode);              // сохранить режим маскировки (0/1/2)
    void connectViaStealthFallback();           // повторить последний сервер по VLESS (вызывает оркестратор при таймауте AWG)
    void connectAfterDeadTunnel();              // «Авто»: туннель встал, но данные не идут — следующая нода из очереди
    // 11.12.2026: запасные пути ОДНОГО сервера на Windows, macOS, iOS и Linux. Сервер отдаёт в candidates[] все пути
    // (прямой, через CDN, через российские входы). Служба Android перебирает их сама; остальные платформы брали только
    // первый и при мёртвом пути показывали «данные не проходят», хотя рядом лежал рабочий.
    bool hasNextPath() const;                   // остался ли у текущего сервера ещё не испробованный путь (на Android — всегда нет)
    void connectViaNextPath();                  // поднять следующий путь того же сервера: без запроса к серверу, через configReady
    // Проба живости туннеля: GET /ping сквозь VPN → сигнал tunnelProbeFinished. forSentinel — проба сторожа посреди
    // сессии: всегда терпеливая (два захода), исход уходит сигналом sessionProbeFinished и на события не влияет.
    void probeTunnel(int attemptsLeft = 2, bool forSentinel = false);
    // 12.12.2026, сторож живости. Туннель снят: есть ли у устройства связь обычной сетью → сигнал directProbeFinished.
    void probeDirect();
#ifdef AMNEZIA_DESKTOP
    // 22.12.2026, срок рукопожатия AmneziaWG при переподключении. Туннель снят: отвечает ли напрямую хотя бы одна
    // наша база (/ping, HTTP 2xx) → сигнал apiDirectProbeFinished. Ответившая база становится текущей.
    void probeApiDirect();
#endif
    // Поднять тот же путь заново (без запроса к серверу, через configReady). afterDeath — связь у устройства есть,
    // а путь молчал: для сервера это переход «с пути на него же», его итог (switch, ok) уйдёт после пробы.
    // false — связи не было: туннель просто возвращается на место, событий нет.
    void reconnectSamePath(bool afterDeath);
    // 11.12.2026: события подключения с Windows, macOS, iOS и Linux → POST /connection/event, в том же виде, что шлёт
    // служба Android (§5.7). До этого сервер видел исход подключения только у Android. На Android вызовы ничего не
    // делают: там события шлёт служба, она жива и в фоне.
    void noteTunnelStarting();                  // конфиг импортирован, туннель поднимается — точка отсчёта времени подъёма
    void reportTunnelUp();                      // «Подключено»: запоминаем время подъёма; само событие tunnel_up уйдёт после пробы
    void reportTunnelDead(const QString &reason); // туннель поднят, но данные не идут, или оборвался сам: tunnel_dead
    void reportConnectFail(const QString &reason); // попытка закончилась без рабочего туннеля: connect_fail
    void reportPathError(int errorCode);        // 21.12.2026: путь VLESS не поднялся, оркестратор идёт к следующему — итога попытки ещё нет
    void reportTunnelError(int errorCode);      // движок подключения вернул ошибку: connect_fail, если за ней не последует запасной путь
    void flushConnectionEvents();               // проба прошла, данные идут: tunnel_up (или switch ok) и отправка очереди
    bool handleDeepLink(const QString &url);    // nvovpn://login?code=XXXX → loginByCode
    QString token() const;
    void loginWithGoogle();                      // Google-вход через polling: открыть браузер + опрашивать /auth/poll
    void loginWithApple();                       // Sign in with Apple через тот же polling-механизм (/app/login/apple)
    void registerAccount(const QString &name, const QString &email, const QString &password); // POST /auth/register → сразу вход (iOS: регистрация внутри приложения)
    void openForgotPassword();                   // восстановление пароля на сайте через активный домен
    QString siteUrl(const QString &path = QString()) const; // 01.10.2026: ссылка на сайт через активный домен (nvovpn.com в РФ закрыт)
    void deleteAccount();                        // POST /auth/account/delete → аккаунт удалён, локальный выход (App Store 5.1.1(v))
    void openWebCabinet(const QString &redirect); // SSO в веб-ЛК: POST /auth/web-login → открыть url ("billing"/"plans"/"")
    void redeemPromo(const QString &code);        // POST /promo/redeem — активация промокода (кросс-промо 5 дней)
    void toggleFavoriteCountry(const QString &countryCode);  // добавить/убрать страну из избранного (сохраняется)
    void registerSuccessfulConnection();  // счётчик успешных коннектов; на 3-м — In-App Review (Android)

    // ---- In-App Purchase (iOS, App Store 3.1.1) ----
    void fetchIapProducts();                     // подтянуть цены 1m/1y из StoreKit (iOS; no-op иначе)
    void purchaseIap(const QString &productId);  // купить продукт → чек в бэкенд → активация подписки
    void restoreIap();                           // «Восстановить покупки» → чеки в бэкенд
    void syncPendingIap();                       // 01.10.2026: дослать незавершённые транзакции (покупка без ответа сервера, продление)

signals:
    void authenticationChanged();
    void busyChanged();
    void connectPendingChanged();
    void userChanged();
    void subscriptionChanged();
    void selectedServerChanged();
    void onboardingChanged();
    void favoritesChanged();
    void stealthModeChanged();
    void lastConnectViaStealthChanged();
    void iapProductsUpdated();                   // цены StoreKit подгрузились
    void iapPurchaseSucceeded(const QString &message);  // покупка активирована на бэкенде
    void iapPurchaseFailed(const QString &message);     // отмена/ошибка покупки или активации

    void loginSucceeded();
    void loginFailed(const QString &message);
    void accountDeleted();                       // аккаунт удалён на сервере, сессия очищена
    void accountDeleteFailed(const QString &message);
    void serversUpdated();
    void configReady(const QString &config, int serverId, const QString &serverName,
                     const QString &vpnKey, const QString &awgIp);
    void subscriptionRequired(const QString &message, const QString &reason);  // 403 — отказ /connect (email_unverified|ip_used|trial_used|no_plan|no_subscription)
    void sessionExpired();                      // 401 — токен отозван/истёк (вход на другом устройстве)
    void loginNotRemembered();                  // вход выполнен, но системное хранилище ключей его не приняло (раз за запуск)
    void errorOccurred(const QString &message);
    void tunnelProbeFinished(bool alive);       // проба туннеля: false = «Подключено», но данные не идут (мёртвый туннель)
    void sessionProbeFinished(bool alive);      // 12.12.2026: то же для пробы сторожа посреди сессии (probeTunnel(…, true))
    void directProbeFinished(bool online);      // 12.12.2026: проверка обычной сетью при снятом туннеле (probeDirect)
#ifdef AMNEZIA_DESKTOP
    void apiDirectProbeFinished(bool apiReachable);   // 22.12.2026: итог probeApiDirect()
#endif
    void connectGenerationChanged();            // 21.12.2026: начата новая попытка либо текущая отменена (см. connectGeneration)

    // Промокод (/promo/redeem): granted → успех; иначе показываем готовый message бэкенда
    // (reason: already_active | code_invalid | code_used | code_empty | email_unverified | disposable).
    void promoSucceeded(const QString &message, int trialDays);
    void promoFailed(const QString &message, const QString &reason);

private:
    QString apiBase() const;                    // текущая база API (api.netguarder.net primary или резерв nvovpn.com)
    QString siteBase() const;                   // корень сайта/OAuth на домене активной базы (для РФ-входа)
    bool isConnectivityError(QNetworkReply *reply) const;  // сетевая недоступность (не HTTP-ошибка) → повод для фолбека базы
    void probeApiBases();                        // GET /ping по всем базам разом — кто жив (выбор базы без ожидания таймаутов)
    void settleApiBase(bool roundFinished);      // итог опроса: первая по списку из пригодных баз становится рабочей
    bool apiBaseUsable(int idx) const;           // недавно ответила на /ping и не отказывала настоящему запросу
    int firstUsableApiBase(int except) const;    // первая по списку пригодная база, кроме указанной; -1 — нет
    bool maybeSwitchBase(QNetworkReply *reply, int startBase);  // при недоступности основного → переключить на резерв (true = переключились, повторять)
    QNetworkRequest makeRequest(const QString &path, bool auth) const;
    void tryNextFailover();                     // следующий сервер в режиме Авто
    QString protoForServer(int serverId) const; // awg/vless по режиму + «памяти» провала awg (адаптивно)
    bool awgRecentlyFailed(int serverId) const; // был ли недавний провал awg на сервере (в пределах TTL)
    void recordAwgFailure(int serverId);        // пометить провал awg на сервере (для VLESS-first)
    void clearAwgFailure(int serverId);         // снять метку (awg снова встал)
    void setBusy(bool busy);
    void setConnectPending(bool pending);
    void setToken(const QString &token);
    // 03.12.2026: вход не зависит от системного хранилища ключей (Windows Credential Manager, Android KeyStore,
    // Keychain). setToken() держит токен в памяти; в хранилище он уходит отдельным шагом — после смены экрана
    // и запросов /user и /servers. Раньше запись стояла первой и ждала хранилище без предела по времени: пока оно
    // молчало, приложение оставалось на экране входа и ни одного запроса с токеном не отправляло.
    void saveToken();                            // отложенное сохранение входа
    void checkTokenSaved();                      // хранилище так и не приняло вход → один раз сказать человеку
    void restoreSavedLogin();                    // хранилище ответило позже запуска → поднять сохранённый вход
    QTimer *m_tokenSaveTimer = nullptr;
    QTimer *m_tokenNoticeTimer = nullptr;
    bool m_notRememberedShown = false;
    bool m_restoreAfterBusy = false;
    void applyUser(const QJsonObject &root);
    QString humanError(QNetworkReply *reply) const;
    void pollGoogleLogin();                      // один тик опроса /auth/poll?ds=...
    void stopGooglePolling();
    void openOAuthPage(const QUrl &url);         // страница входа Apple/Google: iOS — окно внутри приложения, иначе браузер
    // POST /app/iap/apple. 01.10.2026: transactionId завершается в StoreKit только после ответа сервера; при сетевой
    // ошибке — смена домена и повтор; silent — без тостов (досылка при запуске, продления).
    void sendAppleReceipt(const QString &originalTransactionId, const QString &productId,
                          const QString &transactionId = QString(), bool silent = false, int attempt = 0);
    void startIapTransactionListener();          // Transaction.updates → очередь чеков (один раз за запуск)
    bool m_iapListenerStarted = false;
    // 01.10.2026: фоновые чеки (досылка незавершённых и Transaction.updates) — через очередь по одному раз в 400 мс,
    // каждая транзакция не больше одного раза за запуск. На TestFlight 1.0.5 без этого ушло 38 запросов за 4 секунды.
    void enqueueIapTransaction(const QVariantMap &transaction);
    void drainIapQueue();
    QList<QVariantMap> m_iapQueue;
    QSet<QString> m_iapQueued;
    QTimer *m_iapQueueTimer = nullptr;
    static QByteArray clientUserAgent();       // «NvoVPN/1.0.2.235 (iOS 18.6)» — сборка объявляет себя бэкенду в каждом запросе

    QNetworkAccessManager *m_nam;
    // 21.12.2026: пробы (probeTunnel, probeDirect) идут через свой менеджер. Каждой пробе нужно новое соединение, а сброс
    // кэша соединений обрывает незавершённые запросы менеджера; у общего это /user, /servers и события подключения.
    QNetworkAccessManager *m_probeNam;
    SecureQSettings *m_settings;
    NvoServersModel *m_serversModel;

    int m_apiBaseIdx = 0;                        // номер текущей базы API в списке API_BASES (0 — основная api.netguarder.net); запоминается адресом
    int m_baseSwitchesInRow = 0;                 // сколько баз подряд оказались мёртвыми без единого живого ответа (стоп после круга)
    QVector<qint64> m_baseAliveMs;               // когда база последний раз ответила на /ping (мс от эпохи; 0 — не отвечала)
    QVector<qint64> m_baseFailedMs;              // когда база последний раз не ответила на настоящий запрос (0 — не было)
    bool m_tunnelUp = false;                     // туннель поднят: опрос баз шёл бы сквозь него (см. noteTunnelState)
    int m_baseProbesPending = 0;                 // сколько ответов /ping ещё ждём (идёт опрос баз)
    qint64 m_lastBaseSwitchSec = 0;              // когда переключались в последний раз (через минуту счётчик обнуляется)
    QString m_token;
    QString m_userName;
    QString m_userEmail;
    bool m_hasSubscription = false;
    double m_balance = 0.0;
    QString m_balanceFormatted;
    QString m_subPlan;
    QString m_subStatus;
    QString m_subExpiresAt;
    int m_subDaysRemaining = 0;
    int m_selectedServerId = -1;
    bool m_busy = false;
    bool m_connectPending = false;               // запрос конфигурации в пути; не переживает «занято» (см. setBusy)
    bool m_startupAutoConnectSpent = false;      // автоподключение этого запуска уже было либо человек отключился сам
    bool m_onboardingDone = false;
    QStringList m_favoriteCountries;

    // Маскировка (VLESS-фолбек).
    int m_stealthMode = 1;                       // дефолт: авто (фолбек только при провале AWG)
    bool m_lastConnectViaStealth = false;
    int m_lastConnectServerId = -1;              // сервер последнего requestConfig (для фолбека по таймауту)
    QString m_lastProtocol = QStringLiteral("amneziawg");
    int m_awgWatchdogHintMs = 0;                 // 07.10.2026: сколько ждать AWG до маскировки (из ответа /connect)
    bool m_serviceSwitching = false;             // §5.7: служба переключает путь — состояния разрыва игнорируем
    bool m_serviceHasOtherPaths = false;         // см. serviceHasOtherPaths()
    QString vlessUriToServiceConfig(const QString &uri, const QString &description) const; // vless:// → vpnConfig-JSON службы
    void publishServiceExtras(const QJsonObject &root, int serverId, const QString &actualProto, const QString &serverName);
    bool m_autoConnectPending = false;           // текущая попытка — авто-коннект при старте: её ошибку гасим (диалог не показываем)
    bool m_startupGrace = true;                  // окно тишины после запуска: гасим ЛЮБЫЕ ошибки коннекта (restore/авто/Unknown)

    // In-App Purchase (iOS): цены из StoreKit.
    bool m_iapReady = false;
    QString m_iapPrice1m;
    QString m_iapPrice1y;
    QString m_iapPricePerMonth1y;
    bool m_iapLoading = false;
    QString m_iapError;

    // События подключения (11.12.2026, не Android). Очередь в памяти: до kEventQueueMax событий, отправка по одному;
    // событие старше kEventMaxAgeMs не отправляем — время ему ставит сервер, запоздавшее событие вводило бы в заблуждение.
    void queueConnectionEvent(const QString &event, QJsonObject fields);
    void postNextConnectionEvent();
    bool finishSwitch(bool ok);                  // закрыть начатый переход на запасной путь событием switch; false — перехода не было
    QList<QPair<qint64, QJsonObject>> m_eventQueue; // (момент события по m_eventClock, тело запроса)
    bool m_eventInFlight = false;
    QTimer *m_eventRetryTimer = nullptr;         // повтор отправки очереди после временного отказа
    bool m_probeApiFailed = false;               // последняя проба: туннель подтвердила только нейтральная цель, наш API не ответил
    QElapsedTimer m_eventClock;                  // монотонные часы: перевод системного времени не портит длительности
    qint64 m_tunnelStartMs = -1;                 // когда начали поднимать туннель (-1 — попытки нет)
    qint64 m_tunnelUpMs = -1;                    // когда туннель встал (-1 — не поднят)
    qint64 m_pendingUpMs = -1;                   // время подъёма, ждущее пробы: tunnel_up шлём, только когда данные пошли
    QString m_lastDeadReason;                    // причина последнего tunnel_dead — уйдёт в reason перехода на запасной путь
#ifdef AMNEZIA_DESKTOP
    QString m_fallbackReason;   // причина ухода на запасной протокол для ближайшего запроса /connect
#endif
    QString m_switchReason;                      // почему начат текущий переход: no_handshake | tunnel_lost | probe_fail
    // Фаза (поле phase в tunnel_dead, switch, connect_fail): «connect» — с нажатия «Подключить» туннель ещё ни разу не
    // прошёл пробу (первичное подключение); «session» — данные уже шли, а потом что-то случилось. Серверу это нужно,
    // чтобы первичный уход awg → VLESS не попадал в метрику «пережила ли сессия обрыв».
    bool m_sessionProven = false;                // в этой цепочке попыток туннель уже проходил пробу
    QString m_switchPhase;                       // фаза на момент начала текущего перехода
    QString eventPhase() const;
    QString m_currentPath = QStringLiteral("awg"); // путь текущей попытки: awg | vless | vless-direct | vless-cdn | подсказка сервера
    QString m_switchFromPath;                    // идёт переход с этого пути на запасной (пусто — перехода нет)
    qint64 m_switchStartMs = -1;

    // Запасные пути одного сервера (11.12.2026, не Android): список из последнего ответа /connect и то, что из него
    // в этой цепочке уже поднимали. Цепочка — от первого неудачного пути до рабочего либо до конца списка.
    int nextPathIndex() const;
    void resetPathChain();
    QList<QPair<QString, QString>> m_pathCandidates; // (путь, vless://) в порядке сервера
    QStringList m_pathTried;                     // пути, которые в этой цепочке уже поднимали
    bool m_chainEngineError = false;             // в этой цепочке путь отпал из-за ошибки движка, а не пробы (reportPathError)
    int m_pathSwitches = 0;                      // переходов на запасной путь с последнего нажатия «Подключить»
    QString m_pathServerName;                    // имя сервера для configReady запасного пути
    // С какого пути цепочка началась: он идёт в поле proto каждого её switch (так же считает служба Android:
    // «ушли с awg, пробовали vless-direct — нет, vless-cdn — да»), причина и фаза — тоже от начала цепочки.
    QString m_chainFromPath;
    QString m_chainReason;
    QString m_chainPhase;
    // Память «какой путь этого сервера сработал у человека в прошлый раз» (сутки): с него и начинаем, чтобы перебор
    // не повторялся при каждом подключении. Путь сервера «по умолчанию» (path_hint) в памяти не держим.
    QString m_serverFirstPath;                   // первый путь по мнению сервера в последнем ответе /connect
    // 12.12.2026, сторож живости посреди сессии: конфигурация, отданная оркестратору последней (её и поднимаем заново),
    // и момент, когда связь устройства последний раз подтверждена обычной сетью (при снятом туннеле).
    QString m_lastStartConfig;
    QString m_lastStartServerName;
    qint64 m_networkProvenMs = -1;
    bool networkProvenRecently() const;
    int m_sessionWatchHintS = -1;
    QString rememberedPath(int serverId) const;
    bool rememberPath(int serverId, const QString &path);   // true — память пути подтверждена повторным наблюдением
    void forgetPath(int serverId);

    // Авто-failover (ТЗ §12.6): в режиме «Авто» перебираем рабочие ноды молча.
    QList<int> m_failoverQueue;
    bool m_inFailover = false;
    int m_connectGen = 0;                        // 21.12.2026: поколение попытки подключения (connectGeneration)
    void bumpConnectGeneration();

    // Google-вход через polling (без deep-link): открываем браузер, опрашиваем /auth/poll по ds.
    QTimer *m_googlePollTimer = nullptr;
    QString m_googleDs;
    int m_googlePollElapsedMs = 0;
    QString m_oauthProvider;                     // "Google" | "Apple" — чей вход сейчас ждём (для текста ошибки)
};

#endif // NVOAPICONTROLLER_H
