#include "nvoApiController.h"

#include <QNetworkAccessManager>
#include <QCoreApplication>
#include <QNetworkReply>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDateTime>
#include <QUrl>
#include <QUrlQuery>
#include <QSysInfo>
#include <QDesktopServices>
#include <QTimer>
#include <QRandomGenerator>
#include <chrono>
#include <memory>
#include <algorithm>
#include <QDebug>

#if defined(Q_OS_ANDROID)
    #include <QJniObject>
    #include "platforms/android/android_utils.h"
#endif

#if defined(Q_OS_IOS)
    #include "platforms/ios/ios_controller.h"
    #include "platforms/ios/NvoAuthSession.h"
#endif

// In-App Purchase product identifiers (App Store Connect: группа NvoVPN Premium).
namespace {
    const QString kIapProduct1m = QStringLiteral("com.nvovpn.app.premium.1m");
    const QString kIapProduct1y = QStringLiteral("com.nvovpn.app.premium.1y");
}

#include "secureQSettings.h"
#include "core/nvoServiceExtras.h"
#include "core/utils/serialization/serialization.h"
#include <QRegularExpression>
#include "ui/models/api/nvoServersModel.h"
#include "logger.h"
#include "version.h"   // APP_VERSION для User-Agent

namespace
{
    Logger logger("NvoApiController");

    // РФ режет nvovpn.com по SNI → primary = незаблокированный api.netguarder.net (за Cloudflare,
    // ECH, скрытый SNI), nvovpn.com остаётся резервом (на сетевой ошибке переключаемся на него).
    // Раньше первым был nvovpn.com → каждая сессия в РФ висла 6-12с на таймауте, прежде чем
    // переключиться = «бесконечная загрузка» у юзеров при входе.
    // 01.10.2026 (аудит A-3): три базы вместо двух — ru.netguarder.net (прямой российский вход, без Cloudflare)
    // между основной и nvovpn.com (в РФ режется по SNI). Рабочая база запоминается (Conf/nvoApiBase), чтобы после
    // перезапуска не ждать 12 с таймаута на заблокированном домене; перебор циклический, с ограничением
    // «не больше круга без единого живого ответа» (см. maybeSwitchBase).
    // 20.12.2026: пять баз вместо трёх — добавлены api.ntvshara.com и nvohub.com: другие домены с другими
    // сроками продления, из России открываются там, где nvovpn.com и ru.netguarder.net режут. Страховка от
    // потери или блокировки одного домена. Порядок — как нужнее России: за основной сразу две новые.
    constexpr const char *API_BASES[] = {
        "https://api.netguarder.net/api/v1",
        "https://api.ntvshara.com/api/v1",
        "https://nvohub.com/api/v1",
        "https://ru.netguarder.net/api/v1",
        "https://nvovpn.com/api/v1",
    };
    constexpr int API_BASE_COUNT = sizeof(API_BASES) / sizeof(API_BASES[0]);
    // Рабочая база запоминается адресом (Conf/nvoApiBaseUrl), а не номером: номер ломается при любой
    // перестановке списка. Прежний ключ Conf/nvoApiBase — номер в старом списке из трёх баз (до 1.0.6.6
    // включительно); читаем его один раз при переходе и больше не пишем.
    constexpr char API_BASE_KEY[] = "Conf/nvoApiBase";
    constexpr char API_BASE_URL_KEY[] = "Conf/nvoApiBaseUrl";
    constexpr const char *LEGACY_API_BASES[] = {
        "https://api.netguarder.net/api/v1",
        "https://ru.netguarder.net/api/v1",
        "https://nvovpn.com/api/v1",
    };
    constexpr int LEGACY_API_BASE_COUNT = sizeof(LEGACY_API_BASES) / sizeof(LEGACY_API_BASES[0]);

    // Выбор базы: все базы опрашиваются разом (GET /ping?pick=1) — при запуске, при сетевом сбое, после
    // снятия туннеля и раз в kBaseProbePeriodMs; под туннелем опроса нет (см. noteTunnelState). Рабочая база — ПЕРВАЯ ПО СПИСКУ из ответивших, а не самая
    // быстрая: порядок списка — это порядок предпочтения, и на основную приложение возвращается, как только
    // она снова отвечает (последние базы списка — запасные входы, сидеть на них без нужды не надо).
    // Без опроса мёртвые базы перебирались по очереди, по 12 с ожидания на каждую.
    constexpr int kBaseProbeTimeoutMs = 5000;        // предел ожидания ответа /ping
    constexpr int kBaseProbeSettleMs = 2500;         // столько ждём ответ текущей базы, прежде чем уйти на уже ответившую
    constexpr int kBaseProbePeriodMs = 15 * 60000;   // плановый опрос
    constexpr qint64 kBaseAliveTtlMs = 120000;       // сколько верим ответу /ping
    constexpr qint64 kBaseFailPenaltyMs = 600000;    // база, не ответившая на настоящий запрос, столько не выбирается
    constexpr int kBaseProbeAfterTunnelMs = 1500;    // опрос баз после снятия туннеля (см. noteTunnelState)
    constexpr int kBaseProbeAfterTunnelRetryMs = 8000;   // и повтор — если туннель снимался дольше

    int indexOfApiBase(const QString &url)
    {
        for (int i = 0; i < API_BASE_COUNT; ++i) {
            if (url == QLatin1String(API_BASES[i])) {
                return i;
            }
        }
        return -1;
    }

    // Запомненная база: сначала новый ключ (адрес), иначе прежний (номер в старом списке), иначе основная.
    int savedApiBaseIndex(SecureQSettings *settings)
    {
        int idx = indexOfApiBase(settings->value(QString::fromLatin1(API_BASE_URL_KEY)).toString());
        if (idx >= 0) {
            return idx;
        }
        const QVariant legacy = settings->value(QString::fromLatin1(API_BASE_KEY));
        if (legacy.isValid()) {
            const int old = legacy.toInt();
            if (old >= 0 && old < LEGACY_API_BASE_COUNT) {
                idx = indexOfApiBase(QString::fromLatin1(LEGACY_API_BASES[old]));
            }
        }
        return idx >= 0 ? idx : 0;
    }
    // Site/OAuth URL (Google/Apple/веб-кабинет) строим динамически от активной базы (siteBase()) —
    // чтобы в РФ всё шло через тот же незаблокированный домен, а не хардкод nvovpn.com.
    // Apple: redirect_uri host-relative на бэкенде + домен api.netguarder.net заведён в Apple Developer
    // (Services ID com.nvovpn.signin, Return URLs) и принят Apple — проверено.
    constexpr char TOKEN_KEY[] = "Conf/nvoToken";
    constexpr char ONBOARDING_KEY[] = "Conf/nvoOnboardingDone";
    constexpr char FAVORITES_KEY[] = "Conf/nvoFavoriteCountries";
    constexpr char CONNECT_COUNT_KEY[] = "Conf/nvoConnectCount";
    constexpr char REVIEW_ASKED_KEY[] = "Conf/nvoReviewAsked";
    constexpr char STEALTH_MODE_KEY[] = "Conf/nvoStealthMode";
    // 21.12.2026: выбранная страна (сервер) запоминается — раньше после перезапуска и обновления выбор
    // сбрасывался на «Авто». Ключа нет = «Авто».
    constexpr char SELECTED_SERVER_KEY[] = "Conf/nvoSelectedServerId";
    // 05.10.2026 (тикет 353): последний известный статус подписки — чтобы при недоступном API (МТС режет хосты)
    // главный экран не показывал «Подписка неактивна» человеку с оплаченной подпиской. Источник истины — сервер.
    constexpr char HAS_SUB_KEY[] = "Conf/nvoHasSubscription";
    // 03.12.2026: сохранение входа — отдельным шагом после запросов /user и /servers (см. setToken): по первому
    // ответу сервера на запрос с токеном, а если ответа нет — через kTokenSaveDelayMs. Если за kTokenSaveNoticeMs
    // после этого системное хранилище ключей так и не приняло вход — говорим человеку. Срок с запасом: первая
    // запись на Android — это создание двух пар ключей в хранилище системы, на слабых устройствах оно небыстрое.
    constexpr int kTokenSaveDelayMs = 1500;
    constexpr int kTokenSaveNoticeMs = 15000;
    // Адаптивный коннект: «память» о недавнем провале awg по каждому серверу — следующую попытку
    // на нём начинаем сразу с VLESS (не жжём таймаут там, где DPI режет awg). TTL 30 мин → пере-проба.
    constexpr qint64 kAwgFailTtlSec = 1800;
    QString awgFailKey(int serverId) { return QStringLiteral("Conf/nvoAwgFail/%1").arg(serverId); }
    // §5.7: липкая память «на этом сервере работает только CDN» (сеть режет прямые IP). 14 дней — сети меняются.
    constexpr qint64 kPreferCdnTtlSec = 14 * 24 * 3600;
    // 11.12.2026: события подключения с платформ без службы Android. Пределы длительностей — как у службы и у сервера
    // (ms ≤ 3 600 000, alive_s ≤ 604 800): за ними сервер отвечает 422 и событие пропадает.
    constexpr int kEventQueueMax = 50;
    constexpr qint64 kEventMaxAgeMs = 10 * 60 * 1000;
    constexpr int kEventPostTimeoutMs = 6000;
    constexpr int kEventAfterTeardownMs = 2000;   // после снятия туннеля маршрут возвращается за ~1 с — запрос раньше ушёл бы в никуда
    constexpr qint64 kEventMaxMs = 3600000;
    constexpr qint64 kEventMaxAliveSec = 604800;
    constexpr int kEventRetryMs = 60 * 1000;      // повтор отправки очереди после временного отказа (сеть, 5xx, 429)
    // 11.12.2026: вторая, нейтральная цель пробы туннеля. Проба только к нашему API делала его единой точкой отказа:
    // API недоступен с выхода (так было 06.12) — и рабочий туннель признавался мёртвым. Запрос без токена и без
    // подписи приложения, ответ — пустой 204. Адрес уходит и службе Android (ping_urls), у неё проба без заголовков.
    constexpr char kNeutralProbeUrl[] = "https://www.gstatic.com/generate_204";
    QString preferCdnKey(int serverId) { return QStringLiteral("Conf/nvoPreferCdn/%1").arg(serverId); }
    // 11.12.2026: предел переходов на запасной путь с одного нажатия «Подключить» — защита от бесконечной карусели,
    // если сеть ломает пути по очереди. Служба Android держит свой предел (три полных круга по кандидатам).
    constexpr int kPathSwitchMax = 12;
    // Пока у сервера есть ещё не испробованные пути, мёртвый путь незачем ждать 13 с: один круг пробы на 5 с.
    // Ошибочное «мёртв» здесь стоит одного перехода на соседний путь; последнему пути достаётся обычная терпеливая проба.
    // Долгих последствий у одного такого вердикта нет: память пути после него — на час (см. kGoodPathProvisionalTtlSec).
    constexpr int kQuickProbeTimeoutMs = 5000;
    constexpr int kProbeTimeoutMs = 6000;
    // В ускоренном круге нейтральную цель спрашиваем, только если API не ответил за это время (или уже отказал):
    // на рабочем пути API отвечает быстрее, и к постороннему адресу приложение по-прежнему не ходит вовсе.
    constexpr int kQuickNeutralDelayMs = 1200;
    // 12.12.2026, сторож живости посреди сессии: срок проверки обычной сетью при снятом туннеле и время, в течение
    // которого её удачный исход считается свежим («сеть у устройства есть» — пробы запасных путей идут ускоренно).
    constexpr int kDirectProbeTimeoutMs = 4000;
    constexpr qint64 kNetworkProvenTtlMs = 90000;
    // Память удачного запасного пути сервера. Сутки — потом снова пробуем порядок сервера: сети и блокировки меняются.
    constexpr qint64 kGoodPathTtlSec = 24 * 3600;
    // 21.12.2026: одному наблюдению верим час, повторному — сутки. Вердикт «путь мёртв» при первичном подключении
    // выносит ускоренная проба (один круг, 5 с): на медленной или теряющей пакеты сети она ошибается, и одна такая ошибка
    // не должна на сутки менять порядок путей, а тем более на 14 дней отключать AmneziaWG (метка «только CDN»).
    // Первое наблюдение «первый путь сервера мёртв, запасной жив» даёт предварительную память на час. Когда она
    // истечёт, порядок сервера пробуется снова; если итог тот же — память подтверждена. Прежнее наблюдение старше
    // kGoodPathConfirmSec подтверждением не считается.
    constexpr qint64 kGoodPathProvisionalTtlSec = 3600;
    constexpr qint64 kGoodPathConfirmSec = 7 * 24 * 3600;
    QString goodPathKey(int serverId) { return QStringLiteral("Conf/nvoGoodPath/%1").arg(serverId); }

    // Запись памяти пути: «<время, с>|<путь>» — подтверждённая, «<время, с>|<путь>|p» — предварительная. Прежние сборки
    // писали только первый вид; запись с «|p» они читают как путь, которого у сервера нет, и идут по порядку сервера.
    struct GoodPath {
        qint64 ageSec = -1;   // меньше нуля — записи нет либо она испорчена
        QString path;
        bool provisional = false;
        bool valid() const { return ageSec >= 0 && ageSec < (provisional ? kGoodPathProvisionalTtlSec : kGoodPathTtlSec); }
    };
    GoodPath parseGoodPath(const QString &raw)
    {
        GoodPath r;
        const QStringList f = raw.split(QLatin1Char('|'));
        if (f.size() < 2 || f.size() > 3 || (f.size() == 3 && f.at(2) != QStringLiteral("p"))) {
            return r;
        }
        const qint64 ts = f.at(0).toLongLong();
        const qint64 age = QDateTime::currentSecsSinceEpoch() - ts;
        if (ts <= 0 || age < 0 || f.at(1).isEmpty() || f.at(1).size() > 20) {
            return r;
        }
        r.ageSec = age;
        r.path = f.at(1);
        r.provisional = (f.size() == 3);
        return r;
    }

    int httpStatus(QNetworkReply *reply)
    {
        return reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    }

    // Метка экземпляра приложения (6 hex, генерируется один раз и хранится в настройках). Нужна там, где
    // платформа не даёт уникального имени устройства: на iOS machineHostName() = «localhost» у всех, и
    // бэкенд, считая одинаковые имена одним устройством, выбивал первый iPhone при входе со второго (14.09.2026).
    constexpr char DEVICE_TAG_KEY[] = "Conf/nvoDeviceTag";
    QString g_deviceTag;

    // Имя устройства для бэкенда (мульти-девайс): "Windows • hostname", "Android • model".
    // Необязательное поле ≤100 символов — бэкенд различает устройства и вытесняет старейшее по лимиту.
    QString deviceName()
    {
        QString platform;
        QString detail;
#if defined(Q_OS_ANDROID)
        platform = QStringLiteral("Android");
        detail = QJniObject::getStaticObjectField<jstring>("android/os/Build", "MODEL").toString();
        // 01.10.2026 (аудит M-11): два одинаковых телефона в одном аккаунте давали одно имя «Android • <модель>»,
        // и бэкенд, считая одинаковые имена одним устройством, выбивал первый при входе второго. Метка — как на iOS.
        if (!g_deviceTag.isEmpty()) {
            detail += QStringLiteral(" • ") + g_deviceTag;   // «Android • SM-S938B • a1b2c3»
        }
#elif defined(Q_OS_WIN)
        platform = QStringLiteral("Windows");
        detail = QSysInfo::machineHostName();
#elif defined(Q_OS_MACOS)
        platform = QStringLiteral("macOS");
        detail = QSysInfo::machineHostName();
#elif defined(Q_OS_IOS)
        platform = QStringLiteral("iOS");
        detail = QSysInfo::productVersion();     // machineHostName() на iOS = «localhost» (бесполезно в списке устройств)
        if (!g_deviceTag.isEmpty()) {
            detail += QStringLiteral(" • ") + g_deviceTag;   // «iOS • 18.6 • a1b2c3» — уникально для каждого iPhone
        }
#else
        platform = QStringLiteral("Device");
        detail = QSysInfo::machineHostName();
#endif
        const QString name = detail.isEmpty() ? platform : (platform + QStringLiteral(" • ") + detail);
        return name.left(100);
    }
}

NvoApiController::NvoApiController(SecureQSettings *settings, NvoServersModel *serversModel, QObject *parent)
    : QObject(parent),
      m_nam(new QNetworkAccessManager(this)),
      m_probeNam(new QNetworkAccessManager(this)),
      m_settings(settings),
      m_serversModel(serversModel)
{
    m_tokenSaveTimer = new QTimer(this);
    m_tokenSaveTimer->setSingleShot(true);
    m_tokenSaveTimer->setInterval(kTokenSaveDelayMs);
    connect(m_tokenSaveTimer, &QTimer::timeout, this, &NvoApiController::saveToken);
    m_tokenNoticeTimer = new QTimer(this);
    m_tokenNoticeTimer->setSingleShot(true);
    m_tokenNoticeTimer->setInterval(kTokenSaveNoticeMs);
    connect(m_tokenNoticeTimer, &QTimer::timeout, this, &NvoApiController::checkTokenSaved);
    // Приложение закрывают раньше, чем подошло отложенное сохранение, — сохраняем сразу.
    connect(qApp, &QCoreApplication::aboutToQuit, this, [this]() {
        if (m_tokenSaveTimer->isActive()) {
            m_tokenSaveTimer->stop();
            saveToken();
        }
    });

    if (m_settings) {
        connect(m_settings, &SecureQSettings::encryptionKeyArrived, this, &NvoApiController::restoreSavedLogin);
        g_deviceTag = m_settings->value(QString::fromLatin1(DEVICE_TAG_KEY)).toString();
        if (g_deviceTag.isEmpty()) {
            g_deviceTag = QString::number(QRandomGenerator::system()->generate(), 16).rightJustified(8, QLatin1Char('0')).left(6);
            m_settings->setValue(QString::fromLatin1(DEVICE_TAG_KEY), g_deviceTag);
        }
        m_token = QString::fromUtf8(m_settings->value(QString::fromLatin1(TOKEN_KEY)).toByteArray());
        m_apiBaseIdx = savedApiBaseIndex(m_settings);
        m_onboardingDone = m_settings->value(QString::fromLatin1(ONBOARDING_KEY), false).toBool();
        m_favoriteCountries = m_settings->value(QString::fromLatin1(FAVORITES_KEY)).toStringList();
        m_stealthMode = m_settings->value(QString::fromLatin1(STEALTH_MODE_KEY), 1).toInt();
        // Испорченная запись (не число) читалась бы как 0 — «выбран сервер 0»; такую считаем «Авто».
        bool savedOk = false;
        const int savedId = m_settings->value(QString::fromLatin1(SELECTED_SERVER_KEY), -1).toInt(&savedOk);
        m_selectedServerId = (savedOk && savedId >= 0) ? savedId : -1;
        if (!m_token.isEmpty()) {
            m_hasSubscription = m_settings->value(QString::fromLatin1(HAS_SUB_KEY), false).toBool();
        }
    }

    m_baseAliveMs.fill(0, API_BASE_COUNT);
    m_baseFailedMs.fill(0, API_BASE_COUNT);
    QTimer::singleShot(0, this, &NvoApiController::probeApiBases);
    auto *baseProbeTimer = new QTimer(this);
    baseProbeTimer->setInterval(kBaseProbePeriodMs);
    connect(baseProbeTimer, &QTimer::timeout, this, &NvoApiController::probeApiBases);
    baseProbeTimer->start();

    // Окно тишины после запуска: первые секунды авто-коннект и restoreConnection на Android часто
    // падают по гонке инициализации (а на Android любая ошибка — generic ErrorCode 1000), тогда как
    // ручной коннект секундой позже уже работает. Не пугаем пользователя этим диалогом на старте —
    // гасим ошибки коннекта в этом окне. Дальше ошибки показываются как обычно.
    QTimer::singleShot(8000, this, [this]() { m_startupGrace = false; });
    m_eventClock.start();
    m_eventRetryTimer = new QTimer(this);
    m_eventRetryTimer->setSingleShot(true);
    m_eventRetryTimer->setInterval(kEventRetryMs);
    connect(m_eventRetryTimer, &QTimer::timeout, this, &NvoApiController::postNextConnectionEvent);

    // Любой ответ сервера (даже 4xx) = база жива → счётчик переключений обнуляем, иначе после круга
    // по мёртвым базам перебор остался бы заблокированным до перезапуска.
    connect(m_nam, &QNetworkAccessManager::finished, this, [this](QNetworkReply *r) {
        if (r->request().attribute(QNetworkRequest::User).toBool()) {
            return;   // служебный опрос баз (probeApiBases): счётчик перебора по нему не сбрасываем
        }
        if (!isConnectivityError(r)) {
            m_baseSwitchesInRow = 0;
        }
        // Первый ответ на запрос с токеном после входа: запросы ушли и вернулись — теперь сохраняем вход,
        // не дожидаясь запасного таймера.
        if (m_tokenSaveTimer->isActive() && r->request().hasRawHeader(QByteArrayLiteral("Authorization"))) {
            m_tokenSaveTimer->stop();
            saveToken();
        }
    });

#if defined(Q_OS_IOS)
    // 01.10.2026 (аудит M-2): незавершённые покупки досылаем при запуске и после входа; продления ловим слушателем.
    startIapTransactionListener();
    QTimer::singleShot(5000, this, &NvoApiController::syncPendingIap);
    connect(this, &NvoApiController::loginSucceeded, this, &NvoApiController::syncPendingIap);
#endif
}

bool NvoApiController::isAuthenticated() const { return !m_token.isEmpty(); }
bool NvoApiController::isBusy() const { return m_busy; }
bool NvoApiController::connectPending() const { return m_connectPending; }
int NvoApiController::stealthMode() const { return m_stealthMode; }
bool NvoApiController::inStartupGrace() const { return m_startupGrace; }
bool NvoApiController::lastConnectViaStealth() const { return m_lastConnectViaStealth; }
int NvoApiController::lastConnectServerId() const { return m_lastConnectServerId; }
QString NvoApiController::lastProtocol() const { return m_lastProtocol; }
int NvoApiController::awgWatchdogHintMs() const { return m_awgWatchdogHintMs; }
bool NvoApiController::sessionProven() const { return m_sessionProven; }
int NvoApiController::sessionWatchHintS() const { return m_sessionWatchHintS; }
int NvoApiController::connectGeneration() const { return m_connectGen; }
QString NvoApiController::userName() const { return m_userName; }
QString NvoApiController::userEmail() const { return m_userEmail; }
bool NvoApiController::hasSubscription() const { return m_hasSubscription; }
double NvoApiController::balance() const { return m_balance; }
QString NvoApiController::balanceFormatted() const { return m_balanceFormatted; }
QString NvoApiController::subscriptionPlan() const { return m_subPlan; }
QString NvoApiController::subscriptionStatus() const { return m_subStatus; }
QString NvoApiController::subscriptionExpiresAt() const { return m_subExpiresAt; }
int NvoApiController::subscriptionDaysRemaining() const { return m_subDaysRemaining; }
int NvoApiController::selectedServerId() const { return m_selectedServerId; }
bool NvoApiController::onboardingDone() const { return m_onboardingDone; }
QStringList NvoApiController::favoriteCountries() const { return m_favoriteCountries; }
QString NvoApiController::token() const { return m_token; }

void NvoApiController::setOnboardingDone()
{
    if (m_onboardingDone)
        return;
    m_onboardingDone = true;
    if (m_settings)
        m_settings->setValue(QString::fromLatin1(ONBOARDING_KEY), true);
    emit onboardingChanged();
}

void NvoApiController::registerSuccessfulConnection()
{
    // In-App Review (только Android): официальное окно оценки Google Play после 3-го
    // успешного подключения, один раз. Google сам лимитирует показ — спама не будет.
    // На остальных платформах — no-op (ничего не делает, ничего не ломает).
#ifdef Q_OS_ANDROID
    if (!m_settings)
        return;
    if (m_settings->value(QString::fromLatin1(REVIEW_ASKED_KEY), false).toBool())
        return;
    const int n = m_settings->value(QString::fromLatin1(CONNECT_COUNT_KEY), 0).toInt() + 1;
    m_settings->setValue(QString::fromLatin1(CONNECT_COUNT_KEY), n);
    if (n < 3)
        return;
    m_settings->setValue(QString::fromLatin1(REVIEW_ASKED_KEY), true);
    AndroidUtils::runOnAndroidThreadAsync([]() {
        QJniObject activity = AndroidUtils::getActivity();
        if (activity.isValid())
            activity.callMethod<void>("requestInAppReview");
    });
#endif
}

void NvoApiController::toggleFavoriteCountry(const QString &countryCode)
{
    const QString code = countryCode.trimmed().toUpper();
    if (code.isEmpty())
        return;
    if (m_favoriteCountries.contains(code))
        m_favoriteCountries.removeAll(code);
    else
        m_favoriteCountries.append(code);
    if (m_settings)
        m_settings->setValue(QString::fromLatin1(FAVORITES_KEY), m_favoriteCountries);
    emit favoritesChanged();
}

void NvoApiController::setSelectedServerId(int serverId)
{
    if (m_selectedServerId != serverId) {
        m_selectedServerId = serverId;
        if (m_settings) {
            if (serverId >= 0) {
                m_settings->setValue(QString::fromLatin1(SELECTED_SERVER_KEY), serverId);
            } else {
                m_settings->remove(QString::fromLatin1(SELECTED_SERVER_KEY));
            }
        }
        emit selectedServerChanged();
    }
}

void NvoApiController::setStealthMode(int mode)
{
    // 0=выкл, 1=авто, 2=всегда. Любое иное значение приводим к «авто».
    if (mode < 0 || mode > 2) {
        mode = 1;
    }
    if (m_stealthMode != mode) {
        m_stealthMode = mode;
        if (m_settings) {
            m_settings->setValue(QString::fromLatin1(STEALTH_MODE_KEY), mode);
        }
        emit stealthModeChanged();
    }
}

void NvoApiController::connectViaStealthFallback()
{
    // Вызывается оркестратором, когда AWG не поднялся за таймаут. Перезапрашиваем тот же
    // сервер по VLESS. Тот же путь configReady → import → openConnection поднимет xray-туннель.
    if (m_lastConnectServerId < 0 || m_stealthMode == 0 || m_lastProtocol == QStringLiteral("vless")) {
        // Маскировка выключена либо мы уже на VLESS — второго фолбека нет. Запасного пути не будет, поэтому
        // накопленные события (обрыв туннеля) отправляем обычной сетью, когда вернётся маршрут.
        QTimer::singleShot(kEventAfterTeardownMs, this, &NvoApiController::postNextConnectionEvent);
        return;
    }
    // awg на этом сервере не встал — помечаем провал: следующий коннект на него пойдёт сразу VLESS
    // (адаптивно, без потери таймаута). Метка живёт kAwgFailTtlSec и снимается при удачном awg-коннекте.
    recordAwgFailure(m_lastConnectServerId);
    // Keep-alive сокет, по которому ходил awg-запрос, к этому моменту протух: его пакеты успели уйти
    // в мёртвый туннель и остались без ACK. Переиспользование такого соединения = запрос в никуда,
    // поэтому пул соединений сбрасываем и открываем новое (авторизация/куки не трогаются).
    m_nam->clearConnectionCache();
    // Переход на запасной путь: его итог (switch, ok) уйдёт, когда запасной туннель поднимется и пройдёт пробу — или не пройдёт.
    m_switchFromPath = m_currentPath.isEmpty() ? QStringLiteral("awg") : m_currentPath;
    m_switchStartMs = m_eventClock.elapsed();
    // Почему уходим с awg: он был поднят и умер (причина из tunnel_dead) либо не поднялся вовсе.
    m_switchReason = m_lastDeadReason.isEmpty() ? QStringLiteral("no_handshake") : m_lastDeadReason;
    m_switchPhase = eventPhase();
    m_lastDeadReason.clear();
#ifdef AMNEZIA_DESKTOP
    // 22.12.2026: причину ухода сообщаем серверу и в самом запросе (поле fallback_reason, до 40 знаков) — для его
    // отчётов: no_handshake, tunnel_lost, awg_rehandshake_timeout, tunnel_error_<код>. Сервер, который поля не
    // знает, его пропускает.
    m_fallbackReason = m_switchReason.left(40);
#endif
    requestConfig(m_lastConnectServerId, QStringLiteral("vless"));
}

// «Авто»: туннель поднялся, но данные сквозь него не идут (проба /ping не дошла дважды). Эту ноду
// исключаем из очереди и молча пробуем следующую — так человек получает рабочий сервер вместо
// честного, но бесполезного «данные не проходят». 17.09.2026: на iOS такой мёртвый туннель вообще
// не распознавался (проба шла мимо VPN), люди сидели с «Подключено» без интернета.
void NvoApiController::connectAfterDeadTunnel()
{
    const int dead = m_lastConnectServerId;
    if (m_failoverQueue.isEmpty()) {
        m_failoverQueue = m_serversModel ? m_serversModel->onlineServerIdsByLoad() : QList<int>();
    }
    m_failoverQueue.removeAll(dead);
    if (m_failoverQueue.isEmpty()) {
        reportConnectFail(QStringLiteral("all_servers_dead"));
        emit errorOccurred(tr("Соединение установлено, но данные не проходят — вероятно, ваша сеть блокирует VPN. "
                              "Попробуйте другой сервер или другую сеть."));
        return;
    }
    m_inFailover = true;
    // Пакеты keep-alive-соединений успели уйти в мёртвый туннель — пул сбрасываем.
    m_nam->clearConnectionCache();
    resetPathChain();   // дальше другой сервер: цепочка путей прежнего к нему не относится
    tryNextFailover();
}

// ---- Запасные пути одного сервера (11.12.2026; Windows, macOS, iOS, Linux) ----
// Оркестратор зовёт hasNextPath() / connectViaNextPath(), когда VLESS «подключён», а проба сквозь туннель не прошла.
// Порядок путей — как прислал сервер; путь, на котором стоим, и уже испробованные в этой цепочке пропускаем.
// После удачного перехода список испробованных очищается: если рабочий путь позже умрёт, остальные получат новую попытку.

int NvoApiController::nextPathIndex() const
{
    if (m_lastProtocol != QStringLiteral("vless") || m_lastConnectServerId < 0 || m_pathSwitches >= kPathSwitchMax) {
        return -1;
    }
    for (int i = 0; i < m_pathCandidates.size(); ++i) {
        const QString &path = m_pathCandidates.at(i).first;
        if (path != m_currentPath && !m_pathTried.contains(path)) {
            return i;
        }
    }
    return -1;
}

bool NvoApiController::hasNextPath() const
{
#if defined(Q_OS_ANDROID)
    return false;   // на Android пути перебирает служба (AmneziaVpnService.switchTo), она жива и в фоне
#else
    return nextPathIndex() >= 0;
#endif
}

void NvoApiController::resetPathChain()
{
    m_pathTried.clear();
    m_chainEngineError = false;
    m_chainFromPath.clear();
    m_chainReason.clear();
    m_chainPhase.clear();
}

// Память удачного пути (вид записи — см. parseGoodPath). Время не обновляем, пока запись действует, — когда её срок
// выйдет, порядок сервера получает новую попытку, даже если запомненный путь всё это время работал.
QString NvoApiController::rememberedPath(int serverId) const
{
    if (serverId < 0) {
        return QString();
    }
    const GoodPath r = parseGoodPath(m_settings->value(goodPathKey(serverId)).toString());
    return r.valid() ? r.path : QString();
}

// Новое наблюдение: первый путь сервера в этой попытке не заработал, а путь path заработал. Возвращает true, если
// память этого пути подтверждена (наблюдение повторное), — только тогда вызывающий вправе ставить долгую метку.
bool NvoApiController::rememberPath(int serverId, const QString &path)
{
    if (serverId < 0 || path.isEmpty() || path.size() > 20 || path.contains(QLatin1Char('|'))) {
        return false;
    }
    const GoodPath prev = parseGoodPath(m_settings->value(goodPathKey(serverId)).toString());
    const bool same = (prev.ageSec >= 0 && prev.path == path);
    if (same && prev.valid()) {
        return !prev.provisional;   // запись ещё действует: время не обновляем, статус прежний
    }
    // Запись того же пути, срок которой вышел, но само наблюдение ещё свежее, — это подтверждение.
    const bool confirmed = same && prev.ageSec < kGoodPathConfirmSec;
    m_settings->setValue(goodPathKey(serverId),
                         QString::number(QDateTime::currentSecsSinceEpoch()) + QLatin1Char('|') + path
                                 + (confirmed ? QString() : QStringLiteral("|p")));
    return confirmed;
}

void NvoApiController::forgetPath(int serverId)
{
    // Лишний раз хранилище не трогаем: remove() пишет на диск, а зовут нас при каждом удачном подключении.
    if (serverId >= 0 && !m_settings->value(goodPathKey(serverId)).toString().isEmpty()) {
        m_settings->remove(goodPathKey(serverId));
    }
}

void NvoApiController::connectViaNextPath()
{
#if !defined(Q_OS_ANDROID)
    if (m_token.isEmpty()) {
        return;   // 21.12.2026: человек вышел из аккаунта (или сессия истекла) — запасной путь ему не поднимаем
    }
    const int idx = nextPathIndex();
    if (idx < 0) {
        return;
    }
    const QPair<QString, QString> next = m_pathCandidates.at(idx);
    if (m_chainFromPath.isEmpty()) {
        // Цепочка начинается здесь: рабочий либо первый VLESS-путь умер сам (иначе её начал бы неудачный уход с awg).
        m_chainFromPath = m_currentPath;
        m_chainReason = m_lastDeadReason.isEmpty() ? QStringLiteral("probe_fail") : m_lastDeadReason;
        m_chainPhase = eventPhase();
    }
    m_switchFromPath = m_chainFromPath;
    m_switchReason = m_chainReason;
    m_switchPhase = m_chainPhase;
    m_switchStartMs = m_eventClock.elapsed();
    m_lastDeadReason.clear();
    if (!m_pathTried.contains(m_currentPath)) {
        m_pathTried.append(m_currentPath);
    }
    // Запомненный путь не заработал при первичном подключении — память стираем (запись любой давности: она говорила,
    // что путь здесь работает). Обрыв посреди сессии память не трогает (21.12.2026): путь мог замолчать из-за
    // пропавшей сети устройства, а потеря записи отменила бы и её подтверждение. Если путь и правда перекрыли,
    // следующее подключение начнётся с него, не пройдёт пробу — и память сотрётся тогда.
    if (m_chainPhase == QStringLiteral("connect")
            && parseGoodPath(m_settings->value(goodPathKey(m_lastConnectServerId)).toString()).path == m_currentPath) {
        forgetPath(m_lastConnectServerId);
    }
    ++m_pathSwitches;
    m_currentPath = next.first;
    // Keep-alive соединения ушли в мёртвый туннель — следующий запрос к API (события, проба) должен открыть новое.
    m_nam->clearConnectionCache();
    qInfo() << "NvoApiController: запасной путь того же сервера:" << m_switchFromPath << "→" << m_currentPath
            << "сервер" << m_lastConnectServerId << "переход" << m_pathSwitches;
    m_lastStartConfig = next.second;
    m_lastStartServerName = m_pathServerName;
    emit configReady(next.second, m_lastConnectServerId, m_pathServerName, QString(), QString());
#endif
}

// Адаптивный выбор протокола для сервера: «Всегда Stealth» (2) — всегда VLESS; «Авто» (1) — VLESS,
// если awg на этом сервере недавно провалился (иначе awg-first); «Выкл» (0) — только awg.
QString NvoApiController::protoForServer(int serverId) const
{
    if (m_stealthMode == 2) {
        return QStringLiteral("vless");
    }
    if (m_stealthMode == 1 && awgRecentlyFailed(serverId)) {
        return QStringLiteral("vless");
    }
    // §5.7: здесь уже переключались на CDN — awg/прямой путь у этой сети мёртв, сразу VLESS (сервер отдаст CDN первым).
    if (m_stealthMode != 0 && preferCdn(serverId)) {
        return QStringLiteral("vless");
    }
    return QStringLiteral("amneziawg");
}

bool NvoApiController::preferCdn(int serverId) const
{
    if (serverId < 0) {
        return false;
    }
    const qint64 ts = m_settings->value(preferCdnKey(serverId)).toLongLong();
    return ts > 0 && (QDateTime::currentSecsSinceEpoch() - ts) < kPreferCdnTtlSec;
}

bool NvoApiController::serviceSwitching() const
{
    return m_serviceSwitching;
}

// Служба Android перебирает кандидатов, чей путь не равен текущему (AmneziaVpnService.onTunnelDead). Если такие
// есть, окно при мёртвом туннеле не снимает VPN само, а отдаёт перебор службе.
bool NvoApiController::serviceHasOtherPaths() const
{
    return m_serviceHasOtherPaths;
}

void NvoApiController::noteProtoSwitching()
{
    m_serviceSwitching = true;
}

void NvoApiController::noteProtoSwitched(const QString &path, int serverId)
{
    m_serviceSwitching = false;
    // Фактический протокол теперь VLESS: оркестратор не должен считать туннель awg-шным.
    m_lastProtocol = QStringLiteral("vless");
    if (!m_lastConnectViaStealth) {
        m_lastConnectViaStealth = true;
        emit lastConnectViaStealthChanged();
    }
    if (path == QStringLiteral("vless-cdn") && serverId >= 0) {
        m_settings->setValue(preferCdnKey(serverId), QDateTime::currentSecsSinceEpoch());
    }
    qInfo() << "NvoApiController: служба переключила путь на" << path << "сервер" << serverId;
}

// Перебор путей, начатый по сообщению окна, кончился ничем, либо окно перестало его ждать (вышел срок в «Авто»).
// Признак перебора снимается: дальше смены состояния туннеля снова относятся к окну. После неудачного перебора,
// начатого самой службой, признак по-прежнему остаётся до следующего ответа сервера.
void NvoApiController::noteProtoSwitchFailed()
{
    m_serviceSwitching = false;
}

bool NvoApiController::awgRecentlyFailed(int serverId) const
{
    if (serverId < 0) {
        return false;
    }
    const qint64 ts = m_settings->value(awgFailKey(serverId)).toLongLong();
    if (ts <= 0) {
        return false;
    }
    return (QDateTime::currentSecsSinceEpoch() - ts) < kAwgFailTtlSec;
}

void NvoApiController::recordAwgFailure(int serverId)
{
    if (serverId < 0) {
        return;
    }
    m_settings->setValue(awgFailKey(serverId), QDateTime::currentSecsSinceEpoch());
}

void NvoApiController::clearAwgFailure(int serverId)
{
    if (serverId < 0) {
        return;
    }
    m_settings->remove(awgFailKey(serverId));
}

void NvoApiController::notifyConnected()
{
    // awg реально встал на этом сервере — снимаем метку провала, чтобы снова пробовать awg-first.
    if (m_lastProtocol == QStringLiteral("amneziawg")) {
        clearAwgFailure(m_lastConnectServerId);
        // §5.7: прямой путь ожил — липкое «только CDN» на этом сервере больше не актуально.
        if (m_lastConnectServerId >= 0) {
            m_settings->remove(preferCdnKey(m_lastConnectServerId));
        }
    }
}

// §5.7: vless:// (direct Reality или CDN ws+tls) → самостоятельный vpnConfig-JSON, который Android-служба
// поднимает без участия C++ (тот же формат, что после import-пайплайна: protocol=xray + xray_config_data.config).
// Локальные настройки (dns/split tunneling) доложит AndroidController::start из основного конфига.
QString NvoApiController::vlessUriToServiceConfig(const QString &uri, const QString &description) const
{
    QString alias;
    QString error;
    const QJsonObject xray = amnezia::serialization::vless::Deserialize(uri, &alias, &error);
    if (xray.isEmpty()) {
        qWarning() << "NvoApiController: кандидат не разобран:" << error;
        return QString();
    }
    const QString xrayJson = QString::fromUtf8(QJsonDocument(xray).toJson(QJsonDocument::Compact));
    QString hostName;
    static const QRegularExpression hostRe(QStringLiteral("\"address\":\\s*\"([^\"]+)"));
    const QRegularExpressionMatch m = hostRe.match(xrayJson);
    if (m.hasMatch()) {
        hostName = m.captured(1);
    }
    QJsonObject cfg;
    cfg[QStringLiteral("protocol")] = QStringLiteral("xray");
    cfg[QStringLiteral("xray_config_data")] = QJsonObject { { QStringLiteral("config"), xrayJson } };
    cfg[QStringLiteral("hostName")] = hostName;
    cfg[QStringLiteral("description")] = description;
    return QString::fromUtf8(QJsonDocument(cfg).toJson(QJsonDocument::Compact));
}

// §5.7: из ответа /connect собираем для службы кандидаты failover (candidates[] от бэкенда; для старого
// бэкенда — fallback_config как единственный direct-кандидат) и параметры живости/телеметрии.
void NvoApiController::publishServiceExtras(const QJsonObject &root, int serverId, const QString &actualProto,
                                            const QString &serverName)
{
    const QString pathHint = root.value(QStringLiteral("path_hint")).toString();
    const QString currentPath = (actualProto == QStringLiteral("vless"))
            ? (pathHint.isEmpty() ? QStringLiteral("vless-direct") : pathHint)
            : QStringLiteral("awg");
    m_currentPath = currentPath;   // для событий подключения на платформах без службы Android

    QList<QPair<QString, QString>> raw;   // (path, vless://)
    for (const QJsonValue &v : root.value(QStringLiteral("candidates")).toArray()) {
        const QJsonObject c = v.toObject();
        const QString path = c.value(QStringLiteral("path")).toString();
        const QString cfg = c.value(QStringLiteral("config")).toString();
        if (!path.isEmpty() && cfg.startsWith(QStringLiteral("vless://"))) {
            raw.append({ path, cfg });
        }
    }
    if (raw.isEmpty()) {
        const QString fb = root.value(QStringLiteral("fallback_config")).toString();
        if (fb.startsWith(QStringLiteral("vless://"))) {
            raw.append({ QStringLiteral("vless-direct"), fb });
        }
    }
    // Липкая память клиента: CDN первым, если на этом сервере прямой путь уже оказывался мёртвым.
    if (preferCdn(serverId)) {
        std::stable_sort(raw.begin(), raw.end(), [](const QPair<QString, QString> &a, const QPair<QString, QString> &b) {
            return (a.first == QStringLiteral("vless-cdn")) && (b.first != QStringLiteral("vless-cdn"));
        });
    }

#if !defined(Q_OS_ANDROID)
    // Запасные пути этого сервера для платформ без службы: новый ответ сервера — новый список и новая цепочка.
    // У ответа с AmneziaWG список не храним: уход с awg идёт через сервер (connectViaStealthFallback), он пришлёт свой.
    m_pathCandidates = (actualProto == QStringLiteral("vless")) ? raw : QList<QPair<QString, QString>>();
    m_pathServerName = serverName;
    m_serverFirstPath = currentPath;
    m_pathTried.clear();
    m_chainEngineError = false;
#endif

    QJsonArray candidates;
    m_serviceHasOtherPaths = false;
    for (const auto &pair : raw) {
        const QString cfg = vlessUriToServiceConfig(pair.second, serverName);
        if (!cfg.isEmpty()) {
            candidates.append(QJsonObject { { QStringLiteral("path"), pair.first }, { QStringLiteral("config"), cfg } });
            // То же условие, по которому кандидатов отбирает служба: путь не равен текущему.
            m_serviceHasOtherPaths = m_serviceHasOtherPaths || pair.first != currentPath;
        }
    }

    // Служба Android проверяет адреса по порядку и считает туннель живым, если ответил любой. Адресов по-прежнему
    // три (время признания туннеля мёртвым не растёт), но второй теперь нейтральный: недоступность нашего API
    // с выхода больше не выглядит как обрыв туннеля.
    QJsonArray pingUrls;
    pingUrls.append(QString::fromLatin1(API_BASES[m_apiBaseIdx]) + QStringLiteral("/ping"));
    pingUrls.append(QString::fromLatin1(kNeutralProbeUrl));
    pingUrls.append(QString::fromLatin1(API_BASES[(m_apiBaseIdx + 1) % API_BASE_COUNT]) + QStringLiteral("/ping"));
    const QJsonObject liveness {
        { QStringLiteral("ping_urls"), pingUrls },
        { QStringLiteral("api_base"), apiBase() },
        { QStringLiteral("token"), m_token },
        { QStringLiteral("server_id"), serverId },
        { QStringLiteral("path"), currentPath },
    };
    NvoServiceExtras::set(QJsonObject { { QStringLiteral("nvo_candidates"), candidates },
                                        { QStringLiteral("nvo_liveness"), liveness } });
    qInfo() << "NvoApiController: служба получит кандидатов failover:" << candidates.size() << "путь:" << currentPath;
}

// Проба живости туннеля: GET /ping ЧЕРЕЗ VPN (после «Подключено» весь трафик идёт в туннель).
// Ответ есть → туннель реально несёт трафик. У «чёрной дыры» DPI запрос НЕ ошибётся быстро, а
// зависнет — поэтому жёсткий таймаут (TransferTimeoutAttribute). Таймаут/ошибка после ретраев =
// мёртвый туннель (см. CoreController: awg→фолбек на VLESS, VLESS→честный статус вместо «Подключено»).
//
// 11.12.2026: мёртвым туннель признаём, только если не ответили ОБЕ цели — наш API и нейтральный адрес.
// Первая попытка — только API (в обычном случае к постороннему адресу не ходим вовсе). Если она не удалась,
// вторая попытка спрашивает API и нейтральный адрес одновременно: время до вердикта не растёт. Ответил только
// нейтральный адрес — туннель жив, а недоступность API сквозь него уйдёт на сервер пометкой в tunnel_up.
// Ускоренный круг (есть запасные пути того же сервера, см. hasNextPath): одна попытка, 5 с на всё; нейтральную
// цель спрашиваем, только если API не ответил за 1,2 с или уже отказал.
void NvoApiController::probeTunnel(int attemptsLeft, bool forSentinel)
{
    // 17.09.2026: на iOS проба уходила МИМО туннеля — по keep-alive соединению, открытому запросом /connect
    // ещё до подъёма VPN: все 8 проб пяти пользователей iOS 1.0.2 пришли на сервер с адреса самого клиента,
    // а не с выхода ноды (у Android — с выхода). Такая проба «жива» и при мёртвом туннеле.
    // Пул сбрасываем — новое соединение идёт уже через VPN.
    // 21.12.2026: пробы идут через свой менеджер (m_probeNam), и перед каждой пробой сбрасывается только его пул.
    // Сброс пула общего менеджера обрывает его незавершённые запросы (/user, /servers, события): они заканчиваются по
    // сроку ошибкой отмены и выглядят как недоступная база API. Сторож живости пробует каждые десятки секунд, поэтому
    // общий пул пробы больше не трогают. Исключение одно, как и раньше — раз на подключение: первая попытка обычной
    // пробы после «Подключено». Соединения общего менеджера, открытые до подъёма туннеля, после него либо мертвы,
    // либо идут мимо него, и следующий запрос к API не должен попасть на такое.
    m_probeNam->clearConnectionCache();
    if (!forSentinel && attemptsLeft > 1) {
        m_nam->clearConnectionCache();
    }
    // 11.12.2026: у сервера есть ещё не испробованные пути (не Android) — круг один и таймаут короче. Только при
    // первичном подключении: сеть заведомо есть (мы только что получили конфигурацию), и путь, не давший данных
    // сразу после подъёма, скорее всего перекрыт. Посреди сессии молчание чаще значит пропавшую сеть устройства —
    // там проба остаётся терпеливой, в два захода. 12.12.2026: исключение — связь устройства только что подтверждена
    // обычной сетью (сторож живости снял туннель и проверил, см. probeDirect): тогда молчание пути — это молчание пути,
    // и запасные пути перебираются так же быстро, как при первичном подключении. Проба самого сторожа всегда терпеливая.
    const bool quick = !forSentinel && (attemptsLeft > 1) && hasNextPath()
            && (!m_sessionProven || networkProvenRecently());
    const bool lastAttempt = quick || (attemptsLeft <= 1);
    if (attemptsLeft > 1 && !forSentinel) {
        m_probeApiFailed = false;   // начался новый круг проб
    }
    const int timeoutMs = quick ? kQuickProbeTimeoutMs : kProbeTimeoutMs;

    struct Round {
        int pending = 0;
        bool settled = false;
        bool apiFailed = false;
        bool neutralSent = false;
    };
    const auto round = std::make_shared<Round>();
    round->pending = lastAttempt ? 2 : 1;
    // Исход пробы сторожа уходит своим сигналом и состояния событий (m_probeApiFailed) не касается.
    const auto finish = [this, forSentinel](bool alive) {
        if (forSentinel) {
            emit sessionProbeFinished(alive);
        } else {
            emit tunnelProbeFinished(alive);
        }
    };
    const auto answer = [this, round, attemptsLeft, lastAttempt, quick, forSentinel, finish](bool ok, bool fromApi) {
        --round->pending;
        if (fromApi && !ok) {
            round->apiFailed = true;
        }
        if (round->settled) {
            return;   // вердикт уже вынесен по ответу другой цели
        }
        if (ok) {
            round->settled = true;
            // Ответила нейтральная цель. На второй попытке обычного круга первая проба API уже не удалась — помечаем.
            // В ускоренном круге помечаем, только если API к этому мигу уже отказал: нейтральная цель могла
            // ответить раньше ещё не истёкшего запроса к API.
            if (!forSentinel) {
                m_probeApiFailed = !fromApi && (!quick || round->apiFailed);
            }
            finish(true);
            return;
        }
        if (round->pending > 0) {
            return;   // вторая цель ещё не ответила
        }
        round->settled = true;
        if (!lastAttempt) {
            // Один ретрай — чтобы кратковременный сетевой блип не сорвал рабочий туннель.
            QTimer::singleShot(1500, this, [this, attemptsLeft, forSentinel]() { probeTunnel(attemptsLeft - 1, forSentinel); });
            return;
        }
        finish(false);
    };

    // Подпись приложения в запросе к API — та же, что у остальных запросов (makeRequest): по ней сервер узнаёт
    // пробу сквозь туннель среди запросов с адреса выхода.
    QNetworkRequest req = makeRequest(QStringLiteral("/ping?probe=1"), false);
    req.setTransferTimeout(std::chrono::milliseconds(timeoutMs));
    // Нейтральная цель: ни токена, ни подписи приложения, ни куки — обычный запрос пустой страницы.
    const int neutralTimeoutMs = quick ? (kQuickProbeTimeoutMs - kQuickNeutralDelayMs) : timeoutMs;
    const auto sendNeutral = [this, round, answer, neutralTimeoutMs]() {
        if (round->neutralSent || round->settled) {
            return;
        }
        round->neutralSent = true;
        QNetworkRequest neutral { QUrl(QString::fromLatin1(kNeutralProbeUrl)) };
        neutral.setTransferTimeout(std::chrono::milliseconds(neutralTimeoutMs));
        neutral.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
        neutral.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
        QNetworkReply *neutralReply = m_probeNam->get(neutral);
        connect(neutralReply, &QNetworkReply::finished, this, [neutralReply, answer]() {
            neutralReply->deleteLater();
            answer(neutralReply->error() == QNetworkReply::NoError, false);
        });
    };

    QNetworkReply *reply = m_probeNam->get(req);
    connect(reply, &QNetworkReply::finished, this, [reply, answer, sendNeutral, lastAttempt]() {
        reply->deleteLater();
        const bool ok = (reply->error() == QNetworkReply::NoError);
        if (!ok && lastAttempt) {
            sendNeutral();   // API отказал раньше срока — нейтральную цель спрашиваем сразу, не дожидаясь таймера
        }
        answer(ok, true);
    });

    if (quick) {
        QTimer::singleShot(kQuickNeutralDelayMs, this, sendNeutral);
    } else if (lastAttempt) {
        sendNeutral();
    }
}

// ---- Сторож живости посреди сессии (12.12.2026; SessionSentinel, оркестратор — CoreController) ----

bool NvoApiController::networkProvenRecently() const
{
    return m_networkProvenMs >= 0 && (m_eventClock.elapsed() - m_networkProvenMs) < kNetworkProvenTtlMs;
}

// Шаг 2 сторожа: туннель снят, маршрут вернулся на обычную сеть. Есть ли у устройства связь? Спрашиваем сразу все
// адреса API и нейтральную цель. Любой ответ сервера, даже с ошибкой HTTP, значит, что связь есть; «связи нет» —
// только если ни один адрес не ответил вовсе. Запрос помечен ?direct=1: он приходит с адреса самого клиента,
// и в журнале доступа его не спутать с пробой сквозь туннель (?probe=1, адрес выхода сервера).
void NvoApiController::probeDirect()
{
    m_probeNam->clearConnectionCache();   // соединения проб, открытые сквозь снятый туннель, мертвы; общий пул не трогаем
    struct Round {
        int pending = 0;
        bool settled = false;
    };
    const auto round = std::make_shared<Round>();
    const auto answer = [this, round](bool reached) {
        --round->pending;
        if (round->settled) {
            return;
        }
        if (reached) {
            round->settled = true;
            m_networkProvenMs = m_eventClock.elapsed();
            emit directProbeFinished(true);
        } else if (round->pending <= 0) {
            round->settled = true;
            m_networkProvenMs = -1;
            emit directProbeFinished(false);
        }
    };

    QList<QNetworkRequest> requests;
    for (int i = 0; i < API_BASE_COUNT; ++i) {
        QNetworkRequest req(QUrl(QString::fromLatin1(API_BASES[i]) + QStringLiteral("/ping?direct=1")));
        req.setRawHeader(QByteArrayLiteral("User-Agent"), clientUserAgent());
        requests.append(req);
    }
    requests.append(QNetworkRequest { QUrl(QString::fromLatin1(kNeutralProbeUrl)) });   // без подписи приложения
    round->pending = requests.size();
    for (QNetworkRequest &req : requests) {
        req.setTransferTimeout(std::chrono::milliseconds(kDirectProbeTimeoutMs));
        req.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
        req.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
        QNetworkReply *reply = m_probeNam->get(req);
        connect(reply, &QNetworkReply::finished, this, [this, reply, answer]() {
            reply->deleteLater();
            answer(!isConnectivityError(reply));
        });
    }
}

#ifdef AMNEZIA_DESKTOP
// Проверка перед уходом с AmneziaWG по сроку рукопожатия (22.12.2026). Туннель уже снят оркестратором, маршрут
// вернулся на обычную сеть. Уходить на запасной протокол есть смысл, только если до сервера можно достучаться:
// запрос за ним идёт через базу API. Поэтому вердикт выносится по базам, а не по «есть ли интернет вообще»:
// «ответила» — это HTTP 2xx на /ping без ошибки, тот же запрос и тот же признак, что при выборе базы
// (probeApiBases). Отметка о прошлых отказах базы настоящим запросам (m_baseFailedMs) здесь в расчёт не берётся:
// пока туннель ждал рукопожатие, запросы приложения уходили в него и не возвращались, и такие «отказы» есть у
// всех баз подряд — по ним выходило бы, что уйти некуда, хотя базы отвечают.
//
// Все базы и нейтральный адрес спрашиваются одновременно. Первая ответившая база решает дело сразу и становится
// текущей: запрос за запасным протоколом пойдёт на неё, без повторной пробы. Не ответила ни одна — вердикт
// выносится, как только отказала последняя; ответа нейтрального адреса не ждём, на решение он не влияет и нужен
// только журналу (связь есть, но базы закрыты — либо связи нет вовсе).
void NvoApiController::probeApiDirect()
{
    m_probeNam->clearConnectionCache();   // соединения проб, открытые сквозь снятый туннель, мертвы; общий пул не трогаем
    struct Round {
        int basesPending = API_BASE_COUNT;
        bool settled = false;
        int neutral = 0;   // 0 — ответа пока нет, 1 — ответил, -1 — не ответил
    };
    const auto round = std::make_shared<Round>();
    const int generation = m_connectGen;
    const auto settle = [this, round, generation](int answeredBase) {
        if (round->settled) {
            return;
        }
        round->settled = true;
        if (generation != m_connectGen) {
            return;   // человек за это время отключился либо начал подключение сам: вердикт уже никому не нужен
        }
        if (answeredBase >= 0) {
            if (answeredBase != m_apiBaseIdx) {
                m_apiBaseIdx = answeredBase;
                if (m_settings) {
                    m_settings->setValue(QString::fromLatin1(API_BASE_URL_KEY), apiBase());
                }
            }
            logger.info() << "direct API check: a base answered, using it:" << apiBase();
        } else {
            logger.info() << "direct API check: no base answered; neutral target:"
                          << (round->neutral > 0 ? "answered" : (round->neutral < 0 ? "no answer" : "still pending"));
        }
        emit apiDirectProbeFinished(answeredBase >= 0);
    };

    for (int i = 0; i < API_BASE_COUNT; ++i) {
        // Метка r=rehs — только у этой проверки: по ней сервер считает, как часто она случается; обычный выбор базы
        // остаётся /ping?pick=1 без добавок.
        QNetworkRequest req(QUrl(QString::fromLatin1(API_BASES[i]) + QStringLiteral("/ping?pick=1&r=rehs")));
        req.setRawHeader(QByteArrayLiteral("User-Agent"), clientUserAgent());
        req.setTransferTimeout(std::chrono::milliseconds(kDirectProbeTimeoutMs));
        req.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
        req.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
        QNetworkReply *reply = m_probeNam->get(req);
        connect(reply, &QNetworkReply::finished, this, [this, reply, round, settle, generation, i]() {
            reply->deleteLater();
            const int status = httpStatus(reply);
            const bool answered = reply->error() == QNetworkReply::NoError && status >= 200 && status < 300;
            --round->basesPending;
            // Ответ, пришедший уже после подъёма туннеля, мог пройти сквозь него, а пришедший после смены поколения
            // попытки (человек отключился либо начал новое подключение) относится к прежней обстановке: ни вердикту,
            // ни сведениям о базах такой ответ не нужен — отметку «база жива» не ставим.
            if (answered && !m_tunnelUp && generation == m_connectGen) {
                m_baseAliveMs[i] = QDateTime::currentMSecsSinceEpoch();
                settle(i);
            }
            if (round->basesPending <= 0) {
                settle(-1);   // не ответила ни одна (если вердикт уже вынесен, вызов ничего не делает)
            }
        });
    }
    QNetworkRequest neutral { QUrl(QString::fromLatin1(kNeutralProbeUrl)) };   // без подписи приложения
    neutral.setTransferTimeout(std::chrono::milliseconds(kDirectProbeTimeoutMs));
    neutral.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    neutral.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    QNetworkReply *neutralReply = m_probeNam->get(neutral);
    connect(neutralReply, &QNetworkReply::finished, this, [this, neutralReply, round]() {
        neutralReply->deleteLater();
        round->neutral = isConnectivityError(neutralReply) ? -1 : 1;
    });
}

#endif
bool NvoApiController::canReconnectSamePath() const
{
#if defined(Q_OS_ANDROID)
    return false;   // на Android и живость, и пути ведёт служба
#else
    return m_lastProtocol == QStringLiteral("vless") && m_lastConnectServerId >= 0 && !m_lastStartConfig.isEmpty();
#endif
}

void NvoApiController::reconnectSamePath(bool afterDeath)
{
#if defined(Q_OS_ANDROID)
    Q_UNUSED(afterDeath)
#else
    if (!canReconnectSamePath() || m_token.isEmpty()) {
        return;   // поднимать нечего либо некому: человек вышел из аккаунта (21.12.2026)
    }
    if (afterDeath) {
        // Связь у устройства есть, а путь молчал. Поднимаем его заново: зависшее соединение, перезапуск сервера. Серверу
        // это переход «с пути на него же»: заработает — switch ok; нет — следующие пути продолжат ту же цепочку.
        if (m_chainFromPath.isEmpty()) {
            m_chainFromPath = m_currentPath;
            m_chainReason = m_lastDeadReason.isEmpty() ? QStringLiteral("probe_fail") : m_lastDeadReason;
            m_chainPhase = eventPhase();
        }
        m_switchFromPath = m_chainFromPath;
        m_switchReason = m_chainReason;
        m_switchPhase = m_chainPhase;
        m_switchStartMs = m_eventClock.elapsed();
        m_lastDeadReason.clear();
    }
    m_nam->clearConnectionCache();   // прежние соединения ушли в снятый туннель
    qInfo() << "NvoApiController: тот же путь поднимается заново:" << m_currentPath << "сервер" << m_lastConnectServerId
            << (afterDeath ? "(путь молчал при живой сети)" : "(ждём сеть устройства)");
    emit configReady(m_lastStartConfig, m_lastConnectServerId, m_lastStartServerName, QString(), QString());
#endif
}

// ---- События подключения (11.12.2026): Windows, macOS, iOS, Linux. Имена событий и полей — как у службы Android. ----
//
// Смысл событий на сервере (их читают детектор зависаний, сторож и отчёт активаций):
//   tunnel_up    — подключение состоялось И данные идут. Отправляем только после успешной пробы сквозь туннель:
//                  движок VLESS сообщает «Подключено» сразу после запуска, ещё не зная, отвечает ли сервер, а
//                  детектор зависаний считает tunnel_up доказательством рабочей связи.
//   tunnel_dead  — туннель был поднят, но данные не идут (probe_fail) или он оборвался сам (tunnel_lost).
//   switch       — переход awg → запасной путь; ok = запасной путь прошёл пробу; reason — почему ушли с awg.
//                  С 29.12.2026 за удачным switch следом идёт tunnel_up запасного пути.
//   connect_fail — попытка закончилась без рабочего туннеля.
// У tunnel_dead, switch и connect_fail есть поле phase: connect — первичное подключение (с нажатия «Подключить»
// туннель ещё не проходил пробу), session — данные уже шли. По нему сервер отделяет первичный уход awg → VLESS
// (обычное дело в сетях, где AmneziaWG режут) от обрыва посреди сессии.

QString NvoApiController::eventPhase() const
{
    return m_sessionProven ? QStringLiteral("session") : QStringLiteral("connect");
}

void NvoApiController::noteTunnelStarting()
{
    m_tunnelStartMs = m_eventClock.elapsed();
    m_tunnelUpMs = -1;
    m_pendingUpMs = -1;
}

void NvoApiController::reportTunnelUp()
{
    if (m_tunnelStartMs < 0) {
        return;   // «Подключено» без новой попытки (смена сети, повторный сигнал состояния) — уже учтено
    }
    const qint64 now = m_eventClock.elapsed();
    m_pendingUpMs = qBound<qint64>(0, now - m_tunnelStartMs, kEventMaxMs);
    m_tunnelStartMs = -1;
    m_tunnelUpMs = now;
}

bool NvoApiController::finishSwitch(bool ok)
{
    if (m_switchFromPath.isEmpty()) {
        return false;
    }
    const int ms = int(qBound<qint64>(0, m_eventClock.elapsed() - m_switchStartMs, kEventMaxMs));
    // Сервер не ответил на запрос запасного пути — фактического пути нет, остаётся запрошенный («vless»).
    QJsonObject fields { { QStringLiteral("proto"), m_switchFromPath },
                         { QStringLiteral("to"), m_currentPath },
                         { QStringLiteral("ms"), ms },
                         { QStringLiteral("ok"), ok },
                         { QStringLiteral("reason"), m_switchReason },
                         { QStringLiteral("phase"), m_switchPhase } };
    if (m_lastConnectServerId >= 0) {
        fields.insert(QStringLiteral("server_id"), m_lastConnectServerId);
    }
    queueConnectionEvent(QStringLiteral("switch"), fields);
    if (ok) {
        // Запасной путь заработал: цепочка закрыта. Остальным путям — новая попытка, если и он когда-нибудь умрёт.
        if (m_lastConnectServerId >= 0) {
            // Сработал не первый путь сервера — в следующий раз начнём с него; сработал первый — память не нужна.
            // Запоминаем только по итогам первичного подключения: путь, умерший посреди сессии, мог умереть из-за
            // пропавшей сети устройства, и менять из-за этого порядок путей нельзя. И только если первый путь сервера
            // в этой цепочке действительно пробовали: удача на пути, с которого начали по памяти, о первом пути
            // сервера ничего нового не говорит. Цепочка, в которой путь отпал из-за ошибки движка, тоже не наблюдение:
            // такая ошибка говорит о самом устройстве (движок, TUN), а не о том, что путь перекрыт.
            bool known = false;
            for (const auto &c : m_pathCandidates) {
                known = known || (c.first == m_currentPath);
            }
            bool confirmed = false;
            if (m_currentPath == m_serverFirstPath || !known) {
                forgetPath(m_lastConnectServerId);
            } else if (m_switchPhase == QStringLiteral("connect") && m_pathTried.contains(m_serverFirstPath)
                       && !m_chainEngineError) {
                confirmed = rememberPath(m_lastConnectServerId, m_currentPath);
            }
            // Прямой путь в этой цепочке пробовали, а заработал путь через CDN — запоминаем за сервером, что прямой
            // здесь не работает (как служба Android): следующие подключения пойдут сразу по VLESS, без ожидания
            // AmneziaWG. Метка держится 14 дней и снимается только удачным AmneziaWG, а его при ней и включённой
            // маскировке не пробуют, поэтому 21.12.2026 ставим её лишь по подтверждённому наблюдению (см. kGoodPathProvisionalTtlSec) —
            // значит, только при первичном подключении: раньше её ставил и обрыв посреди сессии, и одна неудачная
            // ускоренная проба на медленной сети.
            if (confirmed && m_currentPath.startsWith(QStringLiteral("vless-cdn"))
                    && m_pathTried.contains(QStringLiteral("vless-direct"))) {
                m_settings->setValue(preferCdnKey(m_lastConnectServerId), QDateTime::currentSecsSinceEpoch());
            }
        }
        resetPathChain();
    } else if (m_chainFromPath.isEmpty()) {
        // Запасной путь не заработал. Если у сервера есть ещё пути, их переходы пойдут от того же начала цепочки.
        m_chainFromPath = m_switchFromPath;
        m_chainReason = m_switchReason;
        m_chainPhase = m_switchPhase;
    }
    m_switchFromPath.clear();
    m_switchReason.clear();
    m_switchPhase.clear();
    m_switchStartMs = -1;
    // Время подъёма запасного пути здесь больше не нужно: при удаче его уже взял вызывающий, чтобы следом за
    // switch поставить в очередь tunnel_up (flushConnectionEvents); при неудаче tunnel_up не положен.
    m_pendingUpMs = -1;
    return true;
}

void NvoApiController::reportTunnelDead(const QString &reason)
{
    m_pendingUpMs = -1;   // данные так и не пошли — tunnel_up этому подъёму не положен
    if (finishSwitch(false)) {
        m_tunnelUpMs = -1;
        return;   // не заработал запасной путь: это неудачный переход, а не обрыв рабочего туннеля
    }
    if (m_tunnelUpMs < 0) {
        return;   // туннель не поднимался — объявлять мёртвым нечего
    }
    const int aliveS = int(qBound<qint64>(0, (m_eventClock.elapsed() - m_tunnelUpMs) / 1000, kEventMaxAliveSec));
    m_tunnelUpMs = -1;
    m_lastDeadReason = reason;
    QJsonObject fields { { QStringLiteral("proto"), m_currentPath },
                         { QStringLiteral("alive_s"), aliveS },
                         { QStringLiteral("reason"), reason },
                         { QStringLiteral("phase"), eventPhase() } };
    if (m_lastConnectServerId >= 0) {
        fields.insert(QStringLiteral("server_id"), m_lastConnectServerId);
    }
    queueConnectionEvent(QStringLiteral("tunnel_dead"), fields);
}

void NvoApiController::reportConnectFail(const QString &reason)
{
    finishSwitch(false);   // начатый переход на запасной путь закончился ничем
    m_tunnelStartMs = -1;
    m_tunnelUpMs = -1;
    m_pendingUpMs = -1;
    m_lastDeadReason.clear();
    QJsonObject fields { { QStringLiteral("reason"), reason }, { QStringLiteral("phase"), eventPhase() } };
    // «Сервер подобрать не удалось» — ни сервера, ни пути у такой попытки нет; значения прошлой попытки не подставляем.
    if (reason != QStringLiteral("no_server")) {
        fields.insert(QStringLiteral("proto"), m_currentPath);
        if (m_lastConnectServerId >= 0) {
            fields.insert(QStringLiteral("server_id"), m_lastConnectServerId);
        }
    }
    queueConnectionEvent(QStringLiteral("connect_fail"), fields);
    // Туннеля нет или его сейчас снимают: запрос пойдёт обычной сетью, когда вернётся маршрут.
    QTimer::singleShot(kEventAfterTeardownMs, this, &NvoApiController::postNextConnectionEvent);
}

// 21.12.2026: движок сообщил об ошибке на пути VLESS, а у сервера есть ещё пути, и оркестратор идёт к следующему
// (раньше ошибка одного пути заканчивала попытку). Итог попытки ещё не известен, поэтому connect_fail не шлём:
// неудавшийся переход закрываем (switch ok=false); рабочий туннель, оборвавшийся ошибкой, объявляем мёртвым
// (tunnel_dead с причиной tunnel_error_N); путь, который не поднялся вовсе, станет началом цепочки с той же причиной —
// сервер увидит её в событии switch.
void NvoApiController::reportPathError(int errorCode)
{
    const QString reason = QStringLiteral("tunnel_error_%1").arg(errorCode);
    reportTunnelDead(reason);
    if (m_lastDeadReason.isEmpty() && m_chainFromPath.isEmpty()) {
        m_lastDeadReason = reason;   // путь не поднимался: tunnel_dead ему не положен, причина нужна началу цепочки
    }
    m_chainEngineError = true;
}

void NvoApiController::reportTunnelError(int errorCode)
{
    // Ошибка AmneziaWG при включённой маскировке — не итог попытки: оркестратор уходит на VLESS, и итог сообщит
    // переход (switch). Итог — ошибка VLESS (запасного пути больше нет) или AmneziaWG при выключенной маскировке.
    if (m_lastProtocol != QStringLiteral("vless") && m_stealthMode != 0) {
        return;
    }
    reportConnectFail(QStringLiteral("tunnel_error_%1").arg(errorCode));
}

void NvoApiController::flushConnectionEvents()
{
    // Сюда приходим после успешной пробы сквозь туннель: данные идут.
    m_lastDeadReason.clear();
    // 29.12.2026: tunnel_up уходит и после удачного перехода на запасной путь — следом за его switch, с путём,
    // по которому пошли данные, и временем подъёма именно этого пути. Раньше подъём запасного пути учитывался
    // только событием switch, и подключение, прошедшее через любой переход (AmneziaWG → VLESS, путь → путь),
    // сервер видел как «туннель не поднялся». finishSwitch() время подъёма сбрасывает, поэтому берём его заранее.
    const qint64 upMs = m_pendingUpMs;
    const bool switched = finishSwitch(true);
    if (upMs >= 0) {
        QJsonObject fields { { QStringLiteral("proto"), m_currentPath },
                             { QStringLiteral("ms"), int(upMs) } };
        if (m_lastConnectServerId >= 0) {
            fields.insert(QStringLiteral("server_id"), m_lastConnectServerId);
        }
        if (m_probeApiFailed) {
            // Туннель жив (ответила нейтральная цель), но наш API сквозь него не ответил — серверу стоит это знать.
            fields.insert(QStringLiteral("reason"), QStringLiteral("api_probe_fail"));
        }
        queueConnectionEvent(QStringLiteral("tunnel_up"), fields);
#if !defined(Q_OS_ANDROID)
        // После перехода памятью удачного пути распорядился сам finishSwitch(): здесь её не трогаем.
        if (!switched && m_lastProtocol == QStringLiteral("vless") && m_currentPath == m_serverFirstPath) {
            forgetPath(m_lastConnectServerId);   // первый путь сервера у этого человека работает — память запасного не нужна
        }
#endif
    }
    m_pendingUpMs = -1;
    m_sessionProven = true;   // дальше всё, что случится с этим подключением, — фаза «session»
    postNextConnectionEvent();
}

void NvoApiController::queueConnectionEvent(const QString &event, QJsonObject fields)
{
#if defined(Q_OS_ANDROID)
    Q_UNUSED(event)
    Q_UNUSED(fields)
#else
    if (m_token.isEmpty()) {
        return;
    }
    // Пределы длины — те же, что проверяет сервер (proto и to ≤ 20, reason ≤ 80, app ≤ 40): за ними он ответит 422.
    const auto clip = [&fields](const QString &key, int limit) {
        if (!fields.contains(key)) {
            return;
        }
        const QString v = fields.value(key).toString();
        if (v.isEmpty()) {
            fields.remove(key);
        } else if (v.size() > limit) {
            fields.insert(key, v.left(limit));
        }
    };
    clip(QStringLiteral("proto"), 20);
    clip(QStringLiteral("to"), 20);
    clip(QStringLiteral("reason"), 80);
    fields.insert(QStringLiteral("event"), event);
#if defined(APP_VERSION)
    fields.insert(QStringLiteral("app"), QStringLiteral(APP_VERSION).left(40));
#else
    fields.insert(QStringLiteral("app"), QCoreApplication::applicationVersion().left(40));
#endif
    while (m_eventQueue.size() >= kEventQueueMax) {
        m_eventQueue.removeFirst();
    }
    m_eventQueue.append({ m_eventClock.elapsed(), fields });
#endif
}

void NvoApiController::postNextConnectionEvent()
{
    if (m_eventInFlight || m_token.isEmpty()) {
        return;
    }
    const qint64 now = m_eventClock.elapsed();
    while (!m_eventQueue.isEmpty() && now - m_eventQueue.first().first > kEventMaxAgeMs) {
        m_eventQueue.removeFirst();
    }
    if (m_eventQueue.isEmpty()) {
        return;
    }
    const qint64 stamp = m_eventQueue.first().first;
    QNetworkRequest req = makeRequest(QStringLiteral("/connection/event"), true);
    req.setTransferTimeout(std::chrono::milliseconds(kEventPostTimeoutMs));
    m_eventInFlight = true;
    QNetworkReply *reply = m_nam->post(req, QJsonDocument(m_eventQueue.first().second).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, stamp]() {
        reply->deleteLater();
        m_eventInFlight = false;
        const int status = httpStatus(reply);
        if (status == 0 || status >= 500 || status == 429) {
            // Сети нет, запрос ушёл в мёртвый туннель, сервер сбоит или просит не частить — событие ждёт следующей
            // отправки: по ближайшему поводу либо по таймеру. Старше kEventMaxAgeMs оно всё равно не уйдёт.
            if (!m_eventRetryTimer->isActive()) {
                m_eventRetryTimer->start();
            }
            return;
        }
        if (status == 401) {
            m_eventQueue.clear();   // вход недействителен — эти события уже никому не приписать
            return;
        }
        // 2xx — принято. Прочие 4xx (422 — значение вне пределов сервера): повтор того же события ничего не изменит,
        // убираем его и идём к следующему.
        if (!m_eventQueue.isEmpty() && m_eventQueue.first().first == stamp) {
            m_eventQueue.removeFirst();
        }
        postNextConnectionEvent();
    });
}

// 21.12.2026: действие человека отменяет то, что приложение собиралось сделать само. Раньше
// отложенные шаги (следующий путь через 1,2 с, уход на VLESS, другой сервер в «Авто») и ответы /connect, пришедшие
// позже, смотрели только на флаг оркестратора, а действие человека его не сбрасывало: «Отключить» в паузе перебора
// заканчивалось поднятым следующим путём, выход из аккаунта — туннелем у вышедшего, «Подключить» — двумя подъёмами.
void NvoApiController::bumpConnectGeneration()
{
    ++m_connectGen;
    emit connectGenerationChanged();
}

bool NvoApiController::takeStartupAutoConnect()
{
    if (m_startupAutoConnectSpent) {
        return false;
    }
    m_startupAutoConnectSpent = true;
    return true;
}

void NvoApiController::cancelConnectAttempt()
{
    // Человек сам остановил подключение: автоподключение в этом запуске приложения больше не действует.
    m_startupAutoConnectSpent = true;
    m_inFailover = false;
    m_failoverQueue.clear();
    setBusy(false);   // ответ /connect, если он ещё в пути, будет отброшен и состояние «занято» сам не снимет
    bumpConnectGeneration();
}

void NvoApiController::connectToSelected()
{
    bumpConnectGeneration();   // новая попытка: шаги и ответы прежней к ней не относятся
    // Новая попытка по нажатию или автозапуску: переход на запасной путь, не доведённый прошлой попыткой
    // (человек отключился раньше), к ней не относится — иначе её успех ушёл бы на сервер событием switch.
    m_switchFromPath.clear();
    m_switchReason.clear();
    m_switchPhase.clear();
    m_lastDeadReason.clear();
    m_switchStartMs = -1;
    m_tunnelStartMs = -1;
    m_pendingUpMs = -1;
    m_sessionProven = false;   // с этого нажатия туннель ещё не доказал, что несёт данные: фаза «connect»
    resetPathChain();
    m_pathSwitches = 0;
    // Протокол выбирает protoForServer(): «Всегда Stealth» — VLESS; «Авто» — VLESS, если awg на
    // сервере недавно провалился, иначе awg (фолбек по таймауту); «Выкл» — только awg.
    if (m_selectedServerId >= 0) {
        // Явный выбор страны — без failover (юзер хочет именно её).
        m_inFailover = false;
        m_failoverQueue.clear();
        requestConfig(m_selectedServerId, protoForServer(m_selectedServerId));
        return;
    }

    // Авто (ТЗ §12.6): перебираем рабочие ноды молча, начиная с рекомендованной.
    m_failoverQueue = m_serversModel ? m_serversModel->onlineServerIdsByLoad() : QList<int>();
    m_inFailover = true;
    tryNextFailover();
}

void NvoApiController::connectToSelectedAuto()
{
    // Помечаем попытку как авто-коннект при старте: если она упадёт (частая гонка инициализации
    // на Android — ручной коннект секундой позже уже работает), диалог «ErrorCode» НЕ показываем.
    m_autoConnectPending = true;
    connectToSelected();
}

bool NvoApiController::takeAutoConnectFlag()
{
    const bool wasAuto = m_autoConnectPending;
    m_autoConnectPending = false;
    return wasAuto;
}

void NvoApiController::clearAutoConnectFlag()
{
    m_autoConnectPending = false;
}

void NvoApiController::tryNextFailover()
{
    if (m_failoverQueue.isEmpty()) {
        m_inFailover = false;
        reportConnectFail(QStringLiteral("no_server"));
        emit errorOccurred(tr("Не удалось подобрать сервер, попробуйте позже"));
        return;
    }
    const int id = m_failoverQueue.takeFirst();
    requestConfig(id, protoForServer(id));
}

QByteArray NvoApiController::clientUserAgent()
{
#if defined(APP_VERSION)
    const QString version = QStringLiteral(APP_VERSION);
#else
    const QString version = QCoreApplication::applicationVersion();
#endif
#if defined(Q_OS_IOS)
    const QString platform = QStringLiteral("iOS ") + QSysInfo::productVersion();
#elif defined(Q_OS_ANDROID)
    const QString platform = QStringLiteral("Android ") + QSysInfo::productVersion();
#elif defined(Q_OS_MACOS)
    const QString platform = QStringLiteral("macOS ") + QSysInfo::productVersion();
#elif defined(Q_OS_WIN)
    const QString platform = QStringLiteral("Windows ") + QSysInfo::productVersion();
#else
    const QString platform = QSysInfo::prettyProductName();
#endif
    return QStringLiteral("NvoVPN/%1 (%2)").arg(version, platform).toUtf8();
}

QNetworkRequest NvoApiController::makeRequest(const QString &path, bool auth) const
{
    QNetworkRequest req(QUrl(apiBase() + path));
    // Таймаут: заблокированный домен не должен висеть вечно — быстрее упадёт в сетевую ошибку → фолбек.
    req.setTransferTimeout(std::chrono::milliseconds(12000));
    req.setHeader(QNetworkRequest::ContentTypeHeader, QByteArrayLiteral("application/json"));
    req.setRawHeader(QByteArrayLiteral("Accept"), QByteArrayLiteral("application/json"));
    // 16.09.2026: сборка объявляет себя в каждом запросе — «NvoVPN/1.0.2.235 (iOS 18.6)». Бэкенд по этому
    // отличает iOS-сборки с xray от старых (1.0/1.0.1 без VLESS): имя токена для этого не годится —
    // оно фиксируется при входе и после обновления приложения остаётся старым («iOS • localhost»).
    req.setRawHeader(QByteArrayLiteral("User-Agent"), clientUserAgent());
    if (auth && !m_token.isEmpty()) {
        req.setRawHeader(QByteArrayLiteral("Authorization"), QByteArray("Bearer ") + m_token.toUtf8());
    }
    return req;
}

QString NvoApiController::apiBase() const
{
    return QString::fromLatin1(API_BASES[m_apiBaseIdx]);
}

// Корень сайта/OAuth на ТОМ ЖЕ домене, что и активная API-база: "https://<host>/api/v1" → "https://<host>".
// Важно для РФ — OAuth-вход и веб-кабинет идут через незаблокированный домен, а не хардкод nvovpn.com.
QString NvoApiController::siteBase() const
{
    const QString b = apiBase();
    const int i = b.lastIndexOf(QStringLiteral("/api/v1"));
    return i > 0 ? b.left(i) : b;   // все базы оканчиваются на /api/v1; запасной вариант — сама база, без жёсткого домена
}

// Сетевая ошибка (домен недоступен), а НЕ HTTP-ответ. 401/422/500 значат, что сервер доступен —
// резерв тут не поможет, переключаться нельзя.
bool NvoApiController::isConnectivityError(QNetworkReply *reply) const
{
    switch (reply->error()) {
    case QNetworkReply::ConnectionRefusedError:
    case QNetworkReply::RemoteHostClosedError:
    case QNetworkReply::HostNotFoundError:
    case QNetworkReply::TimeoutError:
    case QNetworkReply::OperationCanceledError:   // Qt: таймаут по setTransferTimeout приходит так
    case QNetworkReply::SslHandshakeFailedError:
    case QNetworkReply::TemporaryNetworkFailureError:
    case QNetworkReply::NetworkSessionFailedError:
    case QNetworkReply::UnknownNetworkError:
    case QNetworkReply::ProxyConnectionRefusedError:
    case QNetworkReply::ProxyConnectionClosedError:
    case QNetworkReply::ProxyNotFoundError:
    case QNetworkReply::ProxyTimeoutError:
        return true;
    default:
        return false;
    }
}

// Основной домен недоступен → переключиться на резервный. Возвращает true, если базу сменили
// (нами или параллельным запросом) и запрос стоит повторить. startBase — база на момент старта запроса.
bool NvoApiController::maybeSwitchBase(QNetworkReply *reply, int startBase)
{
    if (!isConnectivityError(reply)) {
        return false;
    }
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    if (now - m_lastBaseSwitchSec > 60) {
        m_baseSwitchesInRow = 0;   // старое «все мертвы» не держим дольше минуты — сеть могла вернуться
    }
    if (startBase >= 0 && startBase < m_baseFailedMs.size()) {
        m_baseFailedMs[startBase] = QDateTime::currentMSecsSinceEpoch();   // не ответила на настоящий запрос
    }
    if (m_apiBaseIdx == startBase) {
        if (m_baseSwitchesInRow >= API_BASE_COUNT - 1) {
            logger.info() << "all API bases unreachable, not switching further";
            return false;   // полный круг без живого ответа — отдаём ошибку человеку, не крутимся вечно
        }
        // Сначала на первую по списку из пригодных (недавно ответила на /ping и не отказывала настоящему
        // запросу); таких нет — на следующую по списку (циклически: резерв тоже может умереть).
        const int usable = firstUsableApiBase(m_apiBaseIdx);
        m_apiBaseIdx = usable >= 0 ? usable : (m_apiBaseIdx + 1) % API_BASE_COUNT;
        ++m_baseSwitchesInRow;
        m_lastBaseSwitchSec = now;
        if (m_settings) {
            m_settings->setValue(QString::fromLatin1(API_BASE_URL_KEY), apiBase());
        }
        logger.info() << "API base unreachable, switching to:" << apiBase();
        probeApiBases();   // обновить сведения о живых базах; запрос человека это не задерживает
    }
    return m_apiBaseIdx != startBase;   // повторить, если база реально сменилась
}

// База пригодна: недавно ответила на /ping и за последние kBaseFailPenaltyMs не отказывала настоящему запросу
// (бывает, что /ping проходит, а остальное нет — такую базу опрос не должен возвращать сразу же).
bool NvoApiController::apiBaseUsable(int idx) const
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 alive = m_baseAliveMs.value(idx, 0);
    const qint64 failed = m_baseFailedMs.value(idx, 0);
    return alive > 0 && now - alive < kBaseAliveTtlMs && (failed == 0 || now - failed > kBaseFailPenaltyMs);
}

// Первая ПО СПИСКУ пригодная база, кроме указанной (-1 — не исключать никого); -1 — таких нет.
int NvoApiController::firstUsableApiBase(int except) const
{
    for (int idx = 0; idx < API_BASE_COUNT; ++idx) {
        if (idx != except && apiBaseUsable(idx)) {
            return idx;
        }
    }
    return -1;
}

// 21.12.2026: базу API выбираем только по прямой сети. Под туннелем отвечают все пять баз, и опрос «первая по
// списку из ответивших» возвращал приложение на основную и записывал её в настройки; после отключения первый же
// запрос (а после перезапуска — запросы при старте) шёл на базу, которая напрямую в этой сети закрыта, и ждал
// 12 секунд. Теперь под туннелем база не опрашивается и по опросу не меняется (переход по настоящему отказу
// запроса остаётся), а после снятия туннеля опрос делается заново.
void NvoApiController::noteTunnelState(bool up)
{
    if (m_tunnelUp == up) {
        return;
    }
    m_tunnelUp = up;
    if (!up) {
        // Маршруты после снятия туннеля возвращаются около секунды; второй опрос — на случай долгого снятия.
        QTimer::singleShot(kBaseProbeAfterTunnelMs, this, &NvoApiController::probeApiBases);
        QTimer::singleShot(kBaseProbeAfterTunnelRetryMs, this, &NvoApiController::probeApiBases);
    }
}

void NvoApiController::probeApiBases()
{
    if (m_tunnelUp) {
        return;   // под туннелем отвечают все базы: о прямой сети такой опрос ничего не говорит (см. noteTunnelState)
    }
    if (m_baseProbesPending > 0) {
        return;   // опрос уже идёт
    }
    m_baseProbesPending = API_BASE_COUNT;
    for (int i = 0; i < API_BASE_COUNT; ++i) {
        QNetworkRequest req(QUrl(QString::fromLatin1(API_BASES[i]) + QStringLiteral("/ping?pick=1")));
        req.setTransferTimeout(std::chrono::milliseconds(kBaseProbeTimeoutMs));
        req.setRawHeader(QByteArrayLiteral("User-Agent"), clientUserAgent());
        req.setAttribute(QNetworkRequest::User, true);   // метка служебного опроса, см. обработчик m_nam->finished
        QNetworkReply *reply = m_nam->get(req);
        connect(reply, &QNetworkReply::finished, this, [this, reply, i]() {
            reply->deleteLater();
            const int status = httpStatus(reply);
            // Ответ, пришедший уже после подъёма туннеля, мог пройти сквозь него — такую отметку не ставим.
            if (!m_tunnelUp && reply->error() == QNetworkReply::NoError && status >= 200 && status < 300) {
                m_baseAliveMs[i] = QDateTime::currentMSecsSinceEpoch();
            }
            if (--m_baseProbesPending == 0) {
                settleApiBase(true);
            }
        });
    }
    QTimer::singleShot(kBaseProbeSettleMs, this, [this]() { settleApiBase(false); });
}

// Итог опроса. Пока опрос идёт (roundFinished = false), уходим только с базы, которая сама не ответила, —
// чтобы запрос человека не упёрся в 12-секундный таймаут. Когда ответили все (или вышло время), берём первую
// по списку из пригодных: так приложение возвращается на основную базу, когда она снова отвечает.
void NvoApiController::settleApiBase(bool roundFinished)
{
    if (m_tunnelUp) {
        return;   // опрос начался до подъёма туннеля, а закончился под ним — его итог к прямой сети не относится
    }
    if (!roundFinished && apiBaseUsable(m_apiBaseIdx)) {
        return;
    }
    const int best = firstUsableApiBase(-1);
    if (best < 0 || best == m_apiBaseIdx) {
        return;   // не ответил никто (сети нет или закрыто всё) либо менять нечего
    }
    m_apiBaseIdx = best;
    if (m_settings) {
        m_settings->setValue(QString::fromLatin1(API_BASE_URL_KEY), apiBase());
    }
    logger.info() << "API base chosen by the ping round:" << apiBase();
}

void NvoApiController::setBusy(bool busy)
{
    if (m_busy != busy) {
        m_busy = busy;
        emit busyChanged();
    }
    if (!busy) {
        // Ожидание ответа на запрос конфигурации кончается только здесь: успех, отказ, ошибка, отмена и выход из
        // аккаунта снимают «занято», а шаги той же попытки (другая база API, следующий сервер) его не трогают.
        setConnectPending(false);
    }
    if (!busy && m_restoreAfterBusy) {
        m_restoreAfterBusy = false;
        QTimer::singleShot(0, this, &NvoApiController::restoreSavedLogin);
    }
}

void NvoApiController::setConnectPending(bool pending)
{
    if (m_connectPending != pending) {
        m_connectPending = pending;
        emit connectPendingChanged();
    }
}

void NvoApiController::setToken(const QString &token)
{
    const bool wasAuth = !m_token.isEmpty();
    if (m_token != token) {
        m_eventQueue.clear();   // события подключения прежнего входа под другим аккаунтом не отправляем
    }
    m_token = token;
    if (wasAuth && token.isEmpty()) {
        // 21.12.2026: выход из аккаунта или истёкшая сессия — незавершённая попытка подключения, перебор серверов
        // и отложенные шаги восстановления отменяются: туннель у вышедшего человека подниматься не должен.
        m_inFailover = false;
        m_failoverQueue.clear();
        // Запрос /connect, если он в пути, после смены поколения будет отброшен и «занято» сам не снимет:
        // без этой строки экран входа оставался с неактивными кнопками до перезапуска приложения.
        setBusy(false);
        bumpConnectGeneration();
    }
    m_tokenSaveTimer->stop();
    m_tokenNoticeTimer->stop();
    if (m_settings) {
        if (token.isEmpty()) {
            m_settings->remove(QString::fromLatin1(TOKEN_KEY));
        } else {
            // Непустой токен приходит сюда только из успешного входа. Сначала смена экрана и запросы с токеном
            // (их делает вызывающий код сразу после setToken), сохранение — после них, отдельным шагом.
            // Прежний сохранённый вход убираем сразу: если приложение закроют раньше, чем сохранится новый,
            // при следующем запуске не должен подняться вход под прежним аккаунтом.
            m_settings->remove(QString::fromLatin1(TOKEN_KEY));
            m_tokenSaveTimer->start();
        }
    }
    if (wasAuth != !m_token.isEmpty()) {
        emit authenticationChanged();
    }
}

void NvoApiController::saveToken()
{
    if (m_token.isEmpty() || !m_settings) {
        return;
    }
    const QString key = QString::fromLatin1(TOKEN_KEY);
    m_settings->setValue(key, m_token.toUtf8());   // не ждёт хранилище: нет ключа шифрования — токен остаётся в памяти
    if (m_settings->isWritePending(key)) {
        m_tokenNoticeTimer->start();
    }
}

void NvoApiController::checkTokenSaved()
{
    if (m_token.isEmpty() || !m_settings || m_notRememberedShown) {
        return;
    }
    if (!m_settings->isWritePending(QString::fromLatin1(TOKEN_KEY))) {
        return;   // хранилище ответило, вход сохранён
    }
    // Работаем с токеном в памяти; если хранилище ответит позже, вход допишется сам.
    m_notRememberedShown = true;
    qWarning() << "NvoApi: the login is kept in memory only, the system key storage has not accepted it";
    emit loginNotRemembered();
}

void NvoApiController::restoreSavedLogin()
{
    // Системное хранилище ключей ответило уже после запуска: сохранённый вход при старте прочитать не удалось.
    // Если человек за это время не вошёл сам — поднимаем сохранённый.
    if (!m_settings || !m_token.isEmpty()) {
        return;
    }
    if (m_busy) {
        m_restoreAfterBusy = true;   // идёт вход: экран под руками не меняем, вернёмся после него (setBusy)
        return;
    }
    const QString saved = QString::fromUtf8(m_settings->value(QString::fromLatin1(TOKEN_KEY)).toByteArray());
    if (saved.isEmpty()) {
        return;
    }
    qInfo() << "NvoApi: the saved login is restored after a late answer of the system key storage";
    m_token = saved;
    m_hasSubscription = m_settings->value(QString::fromLatin1(HAS_SUB_KEY), false).toBool();
    emit subscriptionChanged();
    emit authenticationChanged();
    refreshUser();
    refreshServers();
    syncPendingIap();   // iOS: разовая досылка покупок при запуске уже прошла с пустым токеном
}

void NvoApiController::login(const QString &email, const QString &password)
{
    setBusy(true);
    const int startBase = m_apiBaseIdx;
    const QJsonObject body { { "email", email }, { "password", password }, { "device_name", deviceName() } };
    QNetworkReply *reply = m_nam->post(makeRequest(QStringLiteral("/auth/login"), false),
                                       QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, email, password, startBase]() {
        reply->deleteLater();
        const int status = httpStatus(reply);
        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        if (reply->error() != QNetworkReply::NoError || status < 200 || status >= 300) {
            if (maybeSwitchBase(reply, startBase)) {   // основной домен недоступен → резерв, повторяем вход
                login(email, password);
                return;
            }
            setBusy(false);
            if (status == 401 || status == 422) {
                // Бэкенд (с 05.09.2026) отдаёт причину: больше половины аккаунтов заведены через
                // Google/Apple, пароля у них нет. Раньше такой человек видел «неверный пароль» и
                // не понимал, что делать (14.09.2026 — так не смог войти и владелец в iOS-сборке).
                const QString reason = root.value(QStringLiteral("reason")).toString();
                const QString provider = root.value(QStringLiteral("provider")).toString();
                if (reason == QStringLiteral("oauth_only") && provider == QStringLiteral("google")) {
                    emit loginFailed(tr("Этот аккаунт создан через Google — нажмите «Войти через Google»"));
                } else if (reason == QStringLiteral("oauth_only") && provider == QStringLiteral("apple")) {
                    emit loginFailed(tr("Этот аккаунт создан через Apple — нажмите «Войти через Apple»"));
                } else {
                    emit loginFailed(tr("Неверный email или пароль"));
                }
                return;
            }
            if (status == 429) {
                emit loginFailed(tr("Слишком много попыток, подождите минуту"));
                return;
            }
            emit loginFailed(humanError(reply));
            return;
        }
        setBusy(false);
        const QString token = root.value(QStringLiteral("token")).toString();
        if (token.isEmpty()) {
            emit loginFailed(tr("Не удалось войти, попробуйте ещё раз"));
            return;
        }
        setToken(token);
        applyUser(root);
        emit loginSucceeded();
        refreshUser();
        refreshServers();
    });
}

void NvoApiController::registerAccount(const QString &name, const QString &email, const QString &password)
{
    // Регистрация внутри приложения (iOS: ссылка на сайт с ценами — риск App Store 3.1.1, поэтому
    // аккаунт создаём здесь). Бэкенд: POST /auth/register (имя, email, пароль ≥ 8, подтверждение) →
    // письмо подтверждения почты + токен устройства — человек сразу внутри, как после входа.
    setBusy(true);
    const int startBase = m_apiBaseIdx;
    const QJsonObject body {
        { QStringLiteral("name"), name },
        { QStringLiteral("email"), email },
        { QStringLiteral("password"), password },
        { QStringLiteral("password_confirmation"), password },
        { QStringLiteral("device_name"), deviceName() }
    };
    QNetworkReply *reply = m_nam->post(makeRequest(QStringLiteral("/auth/register"), false),
                                       QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, name, email, password, startBase]() {
        reply->deleteLater();
        const int status = httpStatus(reply);
        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        if (reply->error() != QNetworkReply::NoError || status < 200 || status >= 300) {
            if (maybeSwitchBase(reply, startBase)) {   // основной домен недоступен → резерв, повторяем
                registerAccount(name, email, password);
                return;
            }
            setBusy(false);
            if (status == 422) {
                const QJsonObject errors = root.value(QStringLiteral("errors")).toObject();
                if (errors.contains(QStringLiteral("email"))) {
                    const QString msg = errors.value(QStringLiteral("email")).toArray().at(0).toString();
                    emit loginFailed(msg.contains(QStringLiteral("taken"), Qt::CaseInsensitive)
                                     ? tr("Такой email уже зарегистрирован — войдите с паролем или через Google/Apple")
                                     : tr("Введите корректный email"));
                } else if (errors.contains(QStringLiteral("password"))) {
                    emit loginFailed(tr("Пароль должен быть не короче 8 символов"));
                } else {
                    emit loginFailed(tr("Проверьте имя, email и пароль"));
                }
                return;
            }
            if (status == 429) {
                emit loginFailed(tr("Слишком много попыток, подождите минуту"));
                return;
            }
            emit loginFailed(humanError(reply));
            return;
        }
        setBusy(false);
        const QString token = root.value(QStringLiteral("token")).toString();
        if (token.isEmpty()) {
            emit loginFailed(tr("Не удалось создать аккаунт, попробуйте ещё раз"));
            return;
        }
        setToken(token);
        applyUser(root);
        emit loginSucceeded();
        refreshUser();
        refreshServers();
    });
}

void NvoApiController::deleteAccount()
{
    // Удаление аккаунта из приложения (App Store 5.1.1(v): раз есть регистрация — обязано быть и удаление).
    // Бэкенд снимает доступы с нод и удаляет пользователя вместе со всеми токенами устройств;
    // локально делаем то же, что logout(), но без запроса /auth/logout — токена уже нет.
    if (m_token.isEmpty()) { emit sessionExpired(); return; }
    setBusy(true);
    const int startBase = m_apiBaseIdx;
    const QJsonObject body { { QStringLiteral("confirm"), true } };
    QNetworkReply *reply = m_nam->post(makeRequest(QStringLiteral("/auth/account/delete"), true),
                                       QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, startBase]() {
        reply->deleteLater();
        if (maybeSwitchBase(reply, startBase)) {   // 01.10.2026: домен недоступен → резерв и повтор
            deleteAccount();
            return;
        }
        setBusy(false);
        const int status = httpStatus(reply);
        if (status == 401) { setToken(QString()); emit sessionExpired(); return; }
        if (reply->error() != QNetworkReply::NoError || status < 200 || status >= 300) {
            emit accountDeleteFailed(humanError(reply));
            return;
        }
        setToken(QString());
        m_userName.clear();
        m_userEmail.clear();
        m_hasSubscription = false;
        if (m_settings) {
            m_settings->remove(QString::fromLatin1(HAS_SUB_KEY));
        }
        m_subPlan.clear();
        m_subStatus.clear();
        m_subExpiresAt.clear();
        m_subDaysRemaining = 0;
        emit userChanged();
        emit subscriptionChanged();
        if (m_serversModel) {
            m_serversModel->updateModel(QJsonArray());
        }
        emit accountDeleted();
    });
}

QString NvoApiController::siteUrl(const QString &path) const
{
    return siteBase() + path;
}

void NvoApiController::openForgotPassword()
{
    // Восстановление пароля — страница сайта через активный домен (в РФ nvovpn.com режется по SNI).
    QDesktopServices::openUrl(QUrl(siteBase() + QStringLiteral("/forgot-password")));
}

void NvoApiController::loginByCode(const QString &code)
{
    setBusy(true);
    const int startBase = m_apiBaseIdx;
    const QJsonObject body { { "code", code }, { "device_name", deviceName() } };
    QNetworkReply *reply = m_nam->post(makeRequest(QStringLiteral("/auth/login/code"), false),
                                       QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, code, startBase]() {
        reply->deleteLater();
        const int status = httpStatus(reply);
        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        if (reply->error() != QNetworkReply::NoError || status < 200 || status >= 300) {
            if (maybeSwitchBase(reply, startBase)) {   // 01.10.2026: домен недоступен → резерв и повтор, как у login()
                loginByCode(code);
                return;
            }
            setBusy(false);
            emit loginFailed(status == 401 || status == 404 ? tr("Код неверный или истёк") : humanError(reply));
            return;
        }
        setBusy(false);
        const QString token = root.value(QStringLiteral("token")).toString();
        if (token.isEmpty()) {
            emit loginFailed(tr("Не удалось войти, попробуйте ещё раз"));
            return;
        }
        setToken(token);
        applyUser(root);
        emit loginSucceeded();
        refreshUser();
        refreshServers();
    });
}

void NvoApiController::logout()
{
    if (!m_token.isEmpty()) {
        QNetworkReply *reply = m_nam->post(makeRequest(QStringLiteral("/auth/logout"), true), QByteArray());
        connect(reply, &QNetworkReply::finished, reply, &QNetworkReply::deleteLater);
    }
    setToken(QString());

    m_userName.clear();
    m_userEmail.clear();
    m_hasSubscription = false;
    if (m_settings) {
        m_settings->remove(QString::fromLatin1(HAS_SUB_KEY));
    }
    m_subPlan.clear();
    m_subStatus.clear();
    m_subExpiresAt.clear();
    m_subDaysRemaining = 0;
    emit userChanged();
    emit subscriptionChanged();

    if (m_serversModel) {
        m_serversModel->updateModel(QJsonArray());
    }
}

void NvoApiController::refreshServers()
{
    if (m_token.isEmpty()) {
        return;
    }
    setBusy(true);
    const int startBase = m_apiBaseIdx;
    QNetworkReply *reply = m_nam->get(makeRequest(QStringLiteral("/servers"), true));
    connect(reply, &QNetworkReply::finished, this, [this, reply, startBase]() {
        reply->deleteLater();
        const int status = httpStatus(reply);
        if (status == 401) {
            setBusy(false);
            setToken(QString());
            emit sessionExpired();
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            if (maybeSwitchBase(reply, startBase)) {   // основной недоступен → резерв, повторяем
                refreshServers();
                return;
            }
            setBusy(false);
            emit errorOccurred(humanError(reply));
            return;
        }
        setBusy(false);
        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        if (m_serversModel) {
            m_serversModel->updateModel(root.value(QStringLiteral("servers")).toArray());
            // Запомненного сервера в свежем списке нет (убран или для этой сети список другой) — «Авто»,
            // иначе подключение упиралось бы в отказ сервера. Пустой список выбор не сбрасывает:
            // серверов нет вовсе (например, подписка кончилась), и выбор пригодится, когда они вернутся.
            if (m_selectedServerId >= 0 && m_serversModel->count() > 0) {
                if (m_serversModel->indexOfServerId(m_selectedServerId) < 0) {
                    setSelectedServerId(-1);
                } else {
                    // 21.12.2026: запомненный сервер в списке есть. Окно берёт его имя из списка, а подпись
                    // пересчитывает только по этому сигналу: без него после перезапуска на главном экране
                    // оставалось «Авто», хотя подключение шло к запомненному серверу.
                    emit selectedServerChanged();
                }
            }
        }
        emit serversUpdated();
    });
}

void NvoApiController::refreshUser()
{
    if (m_token.isEmpty()) {
        return;
    }
    const int startBase = m_apiBaseIdx;
    QNetworkReply *reply = m_nam->get(makeRequest(QStringLiteral("/user"), true));
    connect(reply, &QNetworkReply::finished, this, [this, reply, startBase]() {
        reply->deleteLater();
        const int status = httpStatus(reply);
        if (status == 401) {
            setToken(QString());
            emit sessionExpired();
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            if (maybeSwitchBase(reply, startBase)) {   // основной недоступен → резерв, повторяем
                refreshUser();
            }
            return;
        }
        applyUser(QJsonDocument::fromJson(reply->readAll()).object());
    });
}

void NvoApiController::redeemPromo(const QString &code)
{
    const QString trimmed = code.trimmed().toUpper();
    if (trimmed.isEmpty()) {
        emit promoFailed(tr("Введите промокод"), QStringLiteral("code_empty"));
        return;
    }
    if (m_token.isEmpty()) {
        emit sessionExpired();   // нет токена → сначала логин
        return;
    }
    setBusy(true);
    const int startBase = m_apiBaseIdx;
    const QJsonObject body { { "code", trimmed } };
    QNetworkReply *reply = m_nam->post(makeRequest(QStringLiteral("/promo/redeem"), true),
                                       QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, code, startBase]() {
        reply->deleteLater();
        if (maybeSwitchBase(reply, startBase)) {   // 01.10.2026: домен недоступен → резерв и повтор
            redeemPromo(code);
            return;
        }
        setBusy(false);
        const int status = httpStatus(reply);
        if (status == 401) {
            setToken(QString());
            emit sessionExpired();
            return;
        }
        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        const QString reason = root.value(QStringLiteral("reason")).toString();
        const QString message = root.value(QStringLiteral("message")).toString();

        // Осмысленный ответ бэкенда (message приходит готовым на русском, показываем as-is).
        if (!reason.isEmpty() || !message.isEmpty()) {
            if (root.value(QStringLiteral("ok")).toBool() && reason == QStringLiteral("granted")) {
                const int trialDays = root.value(QStringLiteral("trial_days")).toInt();
                emit promoSucceeded(message.isEmpty() ? tr("Промокод активирован") : message, trialDays);
                refreshUser();   // обновить статус подписки → разблокировать подключение
            } else {
                emit promoFailed(message.isEmpty() ? tr("Не удалось активировать промокод") : message, reason);
            }
            return;
        }

        // Нет ответа бэкенда — сетевая/неизвестная ошибка.
        emit promoFailed(humanError(reply), QStringLiteral("network"));
    });
}

void NvoApiController::requestConfig(int serverId, const QString &protocol)
{
    if (m_token.isEmpty()) {
#ifdef AMNEZIA_DESKTOP
        m_fallbackReason.clear();   // запрос не уйдёт: причина ухода не должна достаться следующему, обычному запросу
#endif
        emit errorOccurred(tr("Сначала войдите в аккаунт"));
        return;
    }
    // Запоминаем параметры последнего запроса — нужно оркестратору для VLESS-фолбека по таймауту.
    m_lastConnectServerId = serverId;
    m_lastProtocol = protocol;
    const bool viaStealth = (protocol == QStringLiteral("vless"));
    if (m_lastConnectViaStealth != viaStealth) {
        m_lastConnectViaStealth = viaStealth;
        emit lastConnectViaStealthChanged();
    }
    // Путь для событий подключения: пока сервер не ответил — запрошенный протокол, после ответа его уточнит publishServiceExtras.
    m_currentPath = viaStealth ? QStringLiteral("vless") : QStringLiteral("awg");
    setBusy(true);
    setConnectPending(true);   // до ответа сервера нажатие главной кнопки отменяет попытку
    const int startBase = m_apiBaseIdx;
#ifdef AMNEZIA_DESKTOP
    QJsonObject body { { "server_id", serverId }, { "protocol", protocol },
                       { "device_name", deviceName() } };
    // Причина ухода на запасной протокол (см. connectViaStealthFallback()): только в запросе самого ухода.
    const QString fallbackReason = viaStealth ? m_fallbackReason : QString();
    m_fallbackReason.clear();
    if (!fallbackReason.isEmpty()) {
        body.insert(QStringLiteral("fallback_reason"), fallbackReason);
    }
#else
    const QJsonObject body { { "server_id", serverId }, { "protocol", protocol },
                             { "device_name", deviceName() } };
#endif
    const int gen = m_connectGen;
    QNetworkReply *reply = m_nam->post(makeRequest(QStringLiteral("/connect"), true),
                                       QJsonDocument(body).toJson(QJsonDocument::Compact));
#ifdef AMNEZIA_DESKTOP
    connect(reply, &QNetworkReply::finished, this, [this, reply, serverId, protocol, startBase, gen, fallbackReason]() {
#else
    connect(reply, &QNetworkReply::finished, this, [this, reply, serverId, protocol, startBase, gen]() {
#endif
        reply->deleteLater();
        if (gen != m_connectGen) {
            // 21.12.2026: пока шёл запрос, человек отключился, вышел из аккаунта или начал новую попытку. Этот ответ
            // уже ничей: туннель по нему не поднимаем, перебор серверов не продолжаем, «занято» ведёт новая попытка.
            qInfo() << "NvoApiController: ответ /connect отброшен — попытка отменена или заменена новой";
            return;
        }
        const int status = httpStatus(reply);
        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();

        // 403/401 — не повод для failover (это аккаунт/сессия).
        if (status == 403) {
            m_inFailover = false;
            m_failoverQueue.clear();
            setBusy(false);
            // Бэкенд сам выдаёт авто-триал (2 дня) на /connect, если подписки нет.
            // 403 = реальная причина отказа: email_unverified | ip_used | trial_used | no_plan | no_subscription.
            // Показываем текст от сервера + код причины (клиент НЕ блокирует кнопку до /connect).
            const QString message = root.value(QStringLiteral("error")).toString();
            const QString reason = root.value(QStringLiteral("reason")).toString();
            emit subscriptionRequired(message, reason);
            return;
        }
        if (status == 401) {
            m_inFailover = false;
            m_failoverQueue.clear();
            setToken(QString());
            setBusy(false);
            emit sessionExpired();
            return;
        }

        const QString config = root.value(QStringLiteral("config")).toString();
        const bool failed = (reply->error() != QNetworkReply::NoError) || config.isEmpty();

        if (failed) {
            // Сначала: не заблокирован ли сам API-домен? Сетевая недоступность → резерв и повтор
            // ТОГО ЖЕ сервера. Это не проблема ноды, перебор серверов (failover) тут бесполезен.
            if (maybeSwitchBase(reply, startBase)) {
#ifdef AMNEZIA_DESKTOP
                m_fallbackReason = fallbackReason;   // тот же запрос через другую базу — с той же причиной
#endif
                requestConfig(serverId, protocol);
                return;
            }
            // Режим «Авто» — молча пробуем следующую ноду (ТЗ §12.6).
            if (m_inFailover && !m_failoverQueue.isEmpty()) {
                tryNextFailover();
                return;
            }
            const bool wasExplicit = (m_selectedServerId >= 0);
            m_inFailover = false;
            m_failoverQueue.clear();
            setBusy(false);
            // Сервер ответил ошибкой или без конфигурации — «no_config»; ответа нет вовсе — «api_unreachable»
            // (такое событие уйдёт, только если связь с сервером вернётся за kEventMaxAgeMs).
            reportConnectFail(status > 0 ? QStringLiteral("no_config") : QStringLiteral("api_unreachable"));
            emit errorOccurred(wasExplicit ? tr("Этот сервер сейчас недоступен, выберите другой")
                                           : tr("Не удалось подключиться, попробуйте позже"));
            return;
        }

        // Успех — сбрасываем failover.
        m_inFailover = false;
        m_failoverQueue.clear();
        setBusy(false);
        // Признак маскировки — по ФАКТИЧЕСКОМУ протоколу из ответа, а не по запросу.
        // Сервер мог сам подменить awg на vless (серверный фолбек для старых сборок): тогда
        // человек должен увидеть «Подключено в режиме маскировки», а не гадать, почему стало
        // медленнее. Заодно выравниваем m_lastProtocol — иначе оркестратор счёл бы туннель
        // awg-шным и впустую запустил бы сторож рукопожатия на xray-туннеле.
        const QString actualProto = root.value(QStringLiteral("protocol")).toString();
        if (!actualProto.isEmpty()) {
            m_lastProtocol = actualProto;
            const bool viaStealth = (actualProto == QStringLiteral("vless"));
            if (m_lastConnectViaStealth != viaStealth) {
                m_lastConnectViaStealth = viaStealth;
                emit lastConnectViaStealthChanged();
            }
        }

        // 07.10.2026: сколько ждать AmneziaWG до ухода на маскировку — подсказка сервера (по стране клиента).
        // Читается в CoreController ДО запуска сторожа, поэтому ставим до configReady.
        m_awgWatchdogHintMs = root.value(QStringLiteral("awg_watchdog_ms")).toInt(0);

        const QJsonObject server = root.value(QStringLiteral("server")).toObject();
        // §5.7: кандидаты failover + параметры живости для службы — до configReady (import → start службы).
        m_serviceSwitching = false;
        publishServiceExtras(root, serverId, actualProto, server.value(QStringLiteral("name")).toString());
        QString startConfig = config;
#if !defined(Q_OS_ANDROID)
        // Путь, который у этого человека сработал на этом сервере в прошлый раз (см. rememberPath), пробуем первым.
        // Не сработает — перебор пойдёт по порядку сервера, начиная с его первого пути.
        const QString remembered = (m_lastProtocol == QStringLiteral("vless")) ? rememberedPath(serverId) : QString();
        if (!remembered.isEmpty() && remembered != m_currentPath) {
            for (const auto &c : m_pathCandidates) {
                if (c.first == remembered) {
                    startConfig = c.second;
                    m_currentPath = remembered;
                    qInfo() << "NvoApiController: начинаем с пути, который сработал в прошлый раз:" << remembered;
                    break;
                }
            }
        }
#endif
        // 12.12.2026: что отдали оркестратору — то сторож живости и поднимет заново, если путь замолчит посреди сессии.
        m_lastStartConfig = startConfig;
        m_lastStartServerName = server.value(QStringLiteral("name")).toString();
        m_sessionWatchHintS = root.contains(QStringLiteral("session_watch_s"))
                ? qBound(0, root.value(QStringLiteral("session_watch_s")).toInt(0), 3600) : -1;
        emit configReady(startConfig, serverId, server.value(QStringLiteral("name")).toString(),
                         root.value(QStringLiteral("vpn_key")).toString(),
                         root.value(QStringLiteral("awg_ip")).toString());
    });
}

bool NvoApiController::handleDeepLink(const QString &url)
{
    const QUrl u(url);
    if (u.scheme() != QStringLiteral("nvovpn")) {
        return false;
    }
    // nvovpn://login?code=XXXX (успех) или nvovpn://login?error=... (ошибка Google-входа)
    const bool isLogin = (u.host() == QStringLiteral("login")) || u.path().contains(QStringLiteral("login"));
    if (!isLogin) {
        return false;
    }
    const QUrlQuery query(u);
    const QString error = query.queryItemValue(QStringLiteral("error"));
    if (!error.isEmpty()) {
        emit loginFailed(tr("Не удалось войти через Google, попробуйте ещё раз"));
        return true;
    }
    const QString code = query.queryItemValue(QStringLiteral("code"));
    if (code.isEmpty()) {
        return false;
    }
    loginByCode(code);
    return true;
}

void NvoApiController::loginWithGoogle()
{
    // Polling-флоу (без deep-link, работает на всех платформах):
    // 1) генерим криптослучайный ds, 2) открываем браузер на /app/login/google?ds=...,
    // 3) опрашиваем /auth/poll?ds=... — по готовности получаем токен.
    stopGooglePolling();

    QString ds;
    for (int i = 0; i < 5; ++i) {
        ds += QString::number(QRandomGenerator::system()->generate(), 16).rightJustified(8, QLatin1Char('0'));
    }
    m_googleDs = ds; // 40 hex символов
    m_oauthProvider = QStringLiteral("Google");

    QUrl url(siteBase() + QStringLiteral("/app/login/google"));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("ds"), m_googleDs);
    url.setQuery(q);
    openOAuthPage(url);

    setBusy(true);
    m_googlePollElapsedMs = 0;
    if (!m_googlePollTimer) {
        m_googlePollTimer = new QTimer(this);
        m_googlePollTimer->setInterval(1500);
        connect(m_googlePollTimer, &QTimer::timeout, this, &NvoApiController::pollGoogleLogin);
    }
    m_googlePollTimer->start();
}

void NvoApiController::loginWithApple()
{
    // Sign in with Apple через тот же polling-механизм, что и Google: открываем браузер на
    // /app/login/apple?ds=..., опрашиваем /auth/poll?ds=... (poll провайдер-агностичен — по ds).
    // Переиспользуем m_googleDs/m_googlePollTimer (одновременно активен только один вход).
    stopGooglePolling();

    QString ds;
    for (int i = 0; i < 5; ++i) {
        ds += QString::number(QRandomGenerator::system()->generate(), 16).rightJustified(8, QLatin1Char('0'));
    }
    m_googleDs = ds;
    m_oauthProvider = QStringLiteral("Apple");

    QUrl url(siteBase() + QStringLiteral("/app/login/apple"));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("ds"), m_googleDs);
    url.setQuery(q);
    openOAuthPage(url);

    setBusy(true);
    m_googlePollElapsedMs = 0;
    if (!m_googlePollTimer) {
        m_googlePollTimer = new QTimer(this);
        m_googlePollTimer->setInterval(1500);
        connect(m_googlePollTimer, &QTimer::timeout, this, &NvoApiController::pollGoogleLogin);
    }
    m_googlePollTimer->start();
}

void NvoApiController::openOAuthPage(const QUrl &url)
{
#if defined(Q_OS_IOS)
    // App Review 03.10.2026 (Guideline 4, 1.0.5 отклонена): на iPhone/iPad вход через Apple и Google — внутри
    // приложения (системное окно ASWebAuthenticationSession), а не во внешнем Safari. Окно закрывает
    // stopGooglePolling(); если человек закрыл его сам — тихо прекращаем ждать, без сообщения об ошибке.
    NvoAuthSession::open(url.toString(QUrl::FullyEncoded), [this]() {
        if (m_googlePollTimer && m_googlePollTimer->isActive()) {
            stopGooglePolling();
            setBusy(false);
        }
    });
#else
    QDesktopServices::openUrl(url);
#endif
}

void NvoApiController::stopGooglePolling()
{
    if (m_googlePollTimer) {
        m_googlePollTimer->stop();
    }
    m_googleDs.clear();
#if defined(Q_OS_IOS)
    NvoAuthSession::close(); // вход завершён, отменён, истёк или начат заново — окно входа больше не нужно
#endif
}

void NvoApiController::pollGoogleLogin()
{
    m_googlePollElapsedMs += 1500;
    if (m_googlePollElapsedMs > 120000) { // таймаут ~2 минуты
        stopGooglePolling();
        setBusy(false);
        emit loginFailed(m_oauthProvider == QStringLiteral("Apple")
                         ? tr("Вход через Apple не завершён, попробуйте ещё раз")
                         : tr("Вход через Google не завершён, попробуйте ещё раз"));
        return;
    }

    QUrlQuery q;
    q.addQueryItem(QStringLiteral("ds"), m_googleDs);
    q.addQueryItem(QStringLiteral("device_name"), deviceName());
    const QString path = QStringLiteral("/auth/poll?") + q.query(QUrl::FullyEncoded);

    const int startBase = m_apiBaseIdx;
    QNetworkReply *reply = m_nam->get(makeRequest(path, false));
    connect(reply, &QNetworkReply::finished, this, [this, reply, startBase]() {
        reply->deleteLater();
        // Опрос мог быть остановлен (таймаут/успех/новая попытка) — игнорируем поздний ответ.
        if (!m_googlePollTimer || !m_googlePollTimer->isActive()) {
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            // 01.10.2026: домен недоступен → следующий тик пойдёт на резерв (ds и кэш на бэкенде общие для всех хостов).
            maybeSwitchBase(reply, startBase);
            return; // сетевой сбой — просто ждём следующий тик
        }
        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        const QString status = root.value(QStringLiteral("status")).toString();
        if (status == QStringLiteral("ready")) {
            const QString token = root.value(QStringLiteral("token")).toString();
            if (token.isEmpty()) {
                return; // подождём следующий тик
            }
            stopGooglePolling();
            setToken(token);
            applyUser(root);
            setBusy(false);
            emit loginSucceeded();
            refreshUser();
            refreshServers();
        }
        // "pending" — продолжаем опрос
    });
}

void NvoApiController::openWebCabinet(const QString &redirect)
{
    if (m_token.isEmpty()) {
        QDesktopServices::openUrl(QUrl(siteBase()));
        return;
    }
    QJsonObject body;
    if (!redirect.isEmpty()) {
        body.insert(QStringLiteral("redirect"), redirect);
    }
    const int startBase = m_apiBaseIdx;
    QNetworkReply *reply = m_nam->post(makeRequest(QStringLiteral("/auth/web-login"), true),
                                       QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, redirect, startBase]() {
        reply->deleteLater();
        if (maybeSwitchBase(reply, startBase)) {   // 01.10.2026: домен недоступен → резерв и повтор (кабинет откроется на живом домене)
            openWebCabinet(redirect);
            return;
        }
        const int status = httpStatus(reply);
        if (status == 401) {
            setToken(QString());
            emit sessionExpired();
            return;
        }
        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        const QString url = root.value(QStringLiteral("url")).toString();
        if (reply->error() != QNetworkReply::NoError || url.isEmpty()) {
            // Фолбэк: открыть сайт напрямую (юзер войдёт сам).
            QDesktopServices::openUrl(QUrl(siteBase()));
            return;
        }
        QDesktopServices::openUrl(QUrl(url));
    });
}

void NvoApiController::applyUser(const QJsonObject &root)
{
    const QJsonObject user = root.value(QStringLiteral("user")).toObject();
    if (!user.isEmpty()) {
        m_userName = user.value(QStringLiteral("name")).toString();
        m_userEmail = user.value(QStringLiteral("email")).toString();
        m_hasSubscription = user.value(QStringLiteral("has_subscription")).toBool();
        m_balance = user.value(QStringLiteral("balance")).toDouble();
        m_balanceFormatted = user.value(QStringLiteral("balance_formatted")).toString();
        emit userChanged();
    }

    if (root.contains(QStringLiteral("subscription"))) {
        const QJsonObject sub = root.value(QStringLiteral("subscription")).toObject();
        m_subPlan = sub.value(QStringLiteral("plan_name")).toString();
        m_subStatus = sub.value(QStringLiteral("status")).toString();
        m_subExpiresAt = sub.value(QStringLiteral("expires_at")).toString();
        if (m_subStatus == QStringLiteral("active")) {
            m_hasSubscription = true;
        }

        // Дней до конца подписки. Формат: 2026-07-12T20:27:23.000000Z — берём дату (первые 10 символов).
        const QDate expDate = QDate::fromString(m_subExpiresAt.left(10), QStringLiteral("yyyy-MM-dd"));
        if (expDate.isValid()) {
            const int days = static_cast<int>(QDate::currentDate().daysTo(expDate));
            m_subDaysRemaining = days > 0 ? days : 0;
        } else {
            m_subDaysRemaining = 0;
        }
        emit subscriptionChanged();
    }

    if (m_settings && (!user.isEmpty() || root.contains(QStringLiteral("subscription")))) {
        m_settings->setValue(QString::fromLatin1(HAS_SUB_KEY), m_hasSubscription);   // 05.10.2026: для старта без связи с API
    }
}

QString NvoApiController::humanError(QNetworkReply *reply) const
{
    // Человеческие тексты ошибок (ТЗ §12.6), без технического жаргона.
    switch (reply->error()) {
    case QNetworkReply::HostNotFoundError:
    case QNetworkReply::TemporaryNetworkFailureError:
    case QNetworkReply::NetworkSessionFailedError:
    case QNetworkReply::UnknownNetworkError:
    case QNetworkReply::ConnectionRefusedError:
        // 01.10.2026 (аудит M-12): раньше — «Нет интернета», хотя чаще интернет есть, а заблокирован наш домен.
        return tr("Нет связи с NvoVPN. Проверьте интернет или попробуйте через минуту");
    case QNetworkReply::TimeoutError:
    case QNetworkReply::OperationCanceledError:
        return tr("Сервер NvoVPN не отвечает, попробуйте ещё раз");
    default:
        return tr("Что-то пошло не так, попробуйте ещё раз");
    }
}

// ==================== In-App Purchase (iOS, App Store 3.1.1) ====================
// Покупка идёт через StoreKit (IosController — уже готовый мост к StoreKit2Helper),
// затем чек Apple отправляется на НАШ бэкенд (/app/iap/apple), который проверяет его
// у Apple и активирует подписку на аккаунте. На не-iOS все методы — no-op.

bool NvoApiController::iapReady() const { return m_iapReady; }
bool NvoApiController::iapLoading() const { return m_iapLoading; }
QString NvoApiController::iapError() const { return m_iapError; }
QString NvoApiController::iapPrice1m() const { return m_iapPrice1m; }
QString NvoApiController::iapPrice1y() const { return m_iapPrice1y; }
QString NvoApiController::iapPricePerMonth1y() const { return m_iapPricePerMonth1y; }

void NvoApiController::fetchIapProducts()
{
#if defined(Q_OS_IOS)
    if (m_iapLoading) {
        return;
    }
    m_iapLoading = true;
    m_iapError.clear();
    emit iapProductsUpdated();
    IosController::Instance()->fetchProducts(QStringList { kIapProduct1m, kIapProduct1y },
        [this](const QList<QVariantMap> &products, const QStringList &invalidIds, const QString &errorString) {
            m_iapLoading = false;
            for (const QVariantMap &p : products) {
                const QString pid = p.value(QStringLiteral("productId")).toString();
                const QString displayPrice = p.value(QStringLiteral("displayPrice")).toString();
                if (pid == kIapProduct1m) {
                    m_iapPrice1m = displayPrice;
                } else if (pid == kIapProduct1y) {
                    m_iapPrice1y = displayPrice;
                    m_iapPricePerMonth1y = p.value(QStringLiteral("displayPricePerMonth")).toString();
                }
            }
            m_iapReady = !m_iapPrice1m.isEmpty() || !m_iapPrice1y.isEmpty();
            // Раньше ошибка глоталась (Q_UNUSED): если StoreKit не отдал продукты, кнопки просто
            // оставались серыми без объяснения. Так и было 14.09.2026 сразу после выхода в App Store —
            // подписки не были отправлены на ревью, StoreKit возвращал пустой список. Теперь причина
            // видна и в интерфейсе (iapError), и в логе.
            if (!m_iapReady) {
                qWarning() << "NvoApiController: IAP products unavailable, invalid:" << invalidIds
                           << "error:" << errorString;
                m_iapError = errorString.isEmpty()
                    ? tr("App Store пока не отдаёт варианты подписки. Попробуйте позже.")
                    : tr("Не удалось загрузить цены из App Store: %1").arg(errorString);
            } else if (!invalidIds.isEmpty()) {
                qWarning() << "NvoApiController: some IAP products unavailable:" << invalidIds;
            }
            emit iapProductsUpdated();
        });
#endif
}

void NvoApiController::purchaseIap(const QString &productId)
{
#if defined(Q_OS_IOS)
    if (m_token.isEmpty()) { emit sessionExpired(); return; }
    setBusy(true);
    IosController::Instance()->purchaseProduct(productId,
        [this](bool success, const QString &transactionId, const QString &purchasedProductId,
               const QString &originalTransactionId, const QString &errorString) {
            if (!success) {
                setBusy(false);
                // «Purchase pending» — это не ошибка: Ask to Buy / ожидание подтверждения; транзакция придёт через Transaction.updates.
                if (errorString.contains(QStringLiteral("pending"), Qt::CaseInsensitive)) {
                    emit iapPurchaseFailed(tr("Покупка ожидает подтверждения. Как только App Store её подтвердит, подписка включится сама"));
                    return;
                }
                emit iapPurchaseFailed(errorString.isEmpty() ? tr("Покупка не завершена") : errorString);
                return;
            }
            // StoreKit подтвердил покупку → чек на бэкенд для активации подписки; транзакцию завершим после ответа сервера.
            sendAppleReceipt(originalTransactionId, purchasedProductId, transactionId, false);
        });
#else
    Q_UNUSED(productId)
#endif
}

void NvoApiController::restoreIap()
{
#if defined(Q_OS_IOS)
    if (m_token.isEmpty()) { emit sessionExpired(); return; }
    setBusy(true);
    IosController::Instance()->restorePurchases(
        [this](bool success, const QList<QVariantMap> &transactions, const QString &errorString) {
            if (!success || transactions.isEmpty()) {
                setBusy(false);
                emit iapPurchaseFailed(errorString.isEmpty() ? tr("Активных покупок не найдено") : errorString);
                return;
            }
            // 01.10.2026 (аудит M-2): раньше на сервер уходила только первая транзакция. Теперь — все текущие права
            // (StoreKit отдаёт их отсортированными по дате; тост показываем по первой, остальные — тихо).
            bool first = true;
            for (const QVariantMap &t : transactions) {
                sendAppleReceipt(t.value(QStringLiteral("originalTransactionId")).toString(),
                                 t.value(QStringLiteral("productId")).toString(),
                                 t.value(QStringLiteral("transactionId")).toString(), !first);
                first = false;
            }
        });
#endif
}

void NvoApiController::sendAppleReceipt(const QString &originalTransactionId, const QString &productId,
                                        const QString &transactionId, bool silent, int attempt)
{
    if (m_token.isEmpty()) {
        if (!silent) {
            setBusy(false);
            emit sessionExpired();
        }
        return;   // транзакция остаётся незавершённой — дошлём после входа (syncPendingIap)
    }
    const int startBase = m_apiBaseIdx;
    const QJsonObject body {
        { QStringLiteral("transaction_id"), originalTransactionId },
        { QStringLiteral("product_id"), productId }
    };
    QNetworkReply *reply = m_nam->post(makeRequest(QStringLiteral("/app/iap/apple"), true),
                                       QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, originalTransactionId, productId, transactionId, silent, attempt, startBase]() {
        reply->deleteLater();
        const int status = httpStatus(reply);
        // 01.10.2026 (аудит M-2): раньше — один POST без повтора: сетевой сбой в этот момент = списанные деньги без
        // подписки. Теперь при сетевой ошибке меняем домен и повторяем (до 3 попыток с паузой), а транзакцию
        // в StoreKit завершаем только после ответа сервера — если не вышло, она останется незавершённой и уйдёт при
        // следующем запуске (syncPendingIap).
        if (isConnectivityError(reply) && attempt < 2) {
            maybeSwitchBase(reply, startBase);
            QTimer::singleShot(2000, this, [this, originalTransactionId, productId, transactionId, silent, attempt]() {
                sendAppleReceipt(originalTransactionId, productId, transactionId, silent, attempt + 1);
            });
            return;
        }
        if (!silent) {
            setBusy(false);   // фоновые чеки не трогают индикатор занятости (иначе гасили его посреди входа/подключения)
        }
        if (status == 401) { setToken(QString()); if (!silent) emit sessionExpired(); return; }
        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        const bool ok = (status >= 200 && status < 300) && root.value(QStringLiteral("success")).toBool(true);
        const QString message = root.value(QStringLiteral("message")).toString();
        // 01.10.2026: транзакцию завершаем, когда ответ сервера окончательный: принял (2xx), покупка привязана к другому
        // аккаунту (409) или — для фоновых (продления, досылка) — отверг (4xx, кроме 401/429): выдавать нечего.
        // Иначе StoreKit возвращает её при каждом запуске. Сеть/5xx — оставляем незавершённой, дошлём позже.
        const bool finalAnswer = ok || status == 409
            || (silent && status >= 400 && status < 500 && status != 401 && status != 429);
#if defined(Q_OS_IOS)
        if (finalAnswer && !transactionId.isEmpty()) {
            IosController::Instance()->finishTransaction(transactionId, [](bool) {});
            if (m_settings) {
                m_settings->remove(QStringLiteral("Conf/nvoIapTries/%1").arg(transactionId));
            }
        }
#else
        Q_UNUSED(finalAnswer)
#endif
        if (ok) {
            if (!silent) {
                emit iapPurchaseSucceeded(message.isEmpty() ? tr("Подписка активирована") : message);
            }
            refreshUser();   // обновить статус подписки → разблокировать подключение
        } else {
            qWarning() << "NvoApiController: IAP activation failed, HTTP" << status << message << "tx" << transactionId;
            if (!silent) {
                emit iapPurchaseFailed(message.isEmpty()
                    ? (isConnectivityError(reply) ? tr("Нет связи с сервером NvoVPN. Покупка сохранена — подписка включится при следующем запуске")
                                                  : tr("Не удалось активировать подписку"))
                    : message);
            }
        }
    });
}

void NvoApiController::syncPendingIap()
{
#if defined(Q_OS_IOS)
    if (m_token.isEmpty()) {
        return;
    }
    IosController::Instance()->fetchUnfinishedTransactions([this](const QList<QVariantMap> &transactions) {
        for (const QVariantMap &t : transactions) {
            enqueueIapTransaction(t);
        }
    });
#endif
}

void NvoApiController::enqueueIapTransaction(const QVariantMap &t)
{
#if defined(Q_OS_IOS)
    const QString txId = t.value(QStringLiteral("transactionId")).toString();
    // Одну транзакцию за запуск шлём один раз: её приносят и Transaction.updates (при запуске StoreKit отдаёт туда
    // все незавершённые), и досылка syncPendingIap.
    if (!txId.isEmpty() && !m_iapQueued.contains(txId)) {
        // Предохранитель между запусками: транзакцию, по которой сервер раз за разом не отвечает окончательно
        // (сеть, 5xx), не шлём бесконечно. Окончательный ответ снимает счётчик (см. sendAppleReceipt).
        const QString key = QStringLiteral("Conf/nvoIapTries/%1").arg(txId);
        const int tries = m_settings ? m_settings->value(key, 0).toInt() : 0;
        if (tries >= 5) {
            qWarning() << "NvoApiController: IAP transaction skipped after" << tries << "tries:" << txId;
        } else {
            if (m_settings) m_settings->setValue(key, tries + 1);
            m_iapQueued.insert(txId);
            m_iapQueue.append(t);
        }
    }
    if (m_iapQueue.isEmpty() || m_token.isEmpty()) {
        return;
    }
    if (!m_iapQueueTimer) {
        m_iapQueueTimer = new QTimer(this);
        m_iapQueueTimer->setInterval(400);
        connect(m_iapQueueTimer, &QTimer::timeout, this, &NvoApiController::drainIapQueue);
    }
    if (!m_iapQueueTimer->isActive()) {
        m_iapQueueTimer->start();
    }
#else
    Q_UNUSED(t)
#endif
}

void NvoApiController::drainIapQueue()
{
    if (m_iapQueue.isEmpty() || m_token.isEmpty()) {
        if (m_iapQueueTimer) {
            m_iapQueueTimer->stop();   // без входа подождём: после loginSucceeded очередь запустит syncPendingIap
        }
        return;
    }
    const QVariantMap t = m_iapQueue.takeFirst();
    qInfo() << "NvoApiController: sending IAP transaction" << t.value(QStringLiteral("transactionId")).toString();
    sendAppleReceipt(t.value(QStringLiteral("originalTransactionId")).toString(),
                     t.value(QStringLiteral("productId")).toString(),
                     t.value(QStringLiteral("transactionId")).toString(), true);
}

void NvoApiController::startIapTransactionListener()
{
#if defined(Q_OS_IOS)
    if (m_iapListenerStarted) {
        return;
    }
    m_iapListenerStarted = true;
    IosController::Instance()->startTransactionUpdates([this](const QVariantMap &t) {
        // Продление, Ask to Buy, покупка с другого устройства, незавершённые при запуске: тихо, через очередь.
        enqueueIapTransaction(t);
    });
#endif
}
