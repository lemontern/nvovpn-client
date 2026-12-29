#include "connectionUiController.h"

#if defined(Q_OS_ANDROID) || defined(Q_OS_IOS) || defined(MACOS_NE)
    #include <QGuiApplication>
#else
    #include <QApplication>
#endif

#include "amneziaApplication.h"
#include "core/controllers/serversController.h"
#include "core/models/containerConfig.h"
#include "core/utils/containerEnum.h"

ConnectionUiController::ConnectionUiController(ConnectionController* connectionController,
                                                ServersController* serversController,
                                                QObject *parent)
    : QObject(parent),
      m_connectionController(connectionController),
      m_serversController(serversController)
{
    connect(m_connectionController, &ConnectionController::connectionStateChanged, this, &ConnectionUiController::onConnectionStateChanged);

    connect(this, &ConnectionUiController::connectButtonClicked, this, &ConnectionUiController::toggleConnection, Qt::QueuedConnection);

    m_state = Vpn::ConnectionState::Disconnected;
}

void ConnectionUiController::openConnection()
{
    // 21.12.2026: новая попытка подключения — отметка прошлого «Отключить» к ней не относится. Когда попытка идёт
    // через сервер, отметку снимает оркестратор; до 29.12.2026 «Connect» из трея поднимал сохранённую конфигурацию
    // мимо него, и отметка оставалась: первый настоящий обрыв AmneziaWG в такой сессии принимался за действие
    // человека и не лечился уходом на запасной протокол. Теперь сюда приходит только оркестратор; сброс оставлен.
    m_userInitiatedClose = false;

    const QString serverId = m_serversController->getDefaultServerId();
    if (serverId.isEmpty()) {
        return;
    }

    ErrorCode errorCode = m_connectionController->openConnection(serverId);

    if (errorCode != ErrorCode::NoError) {
        notifyConnectionBlocked(errorCode);
        return;
    }
}

void ConnectionUiController::closeConnection()
{
    m_connectionController->closeConnection();
}

// Пункт «Connect» в трее. Это не переключатель: если попытка подключения уже ждёт ответа сервера, она продолжается;
// без входа в учётную запись оркестратор показывает главное окно.
void ConnectionUiController::requestConnectionByUser()
{
    emit userConnectRequested(false);
}

void ConnectionUiController::closeConnectionByUser()
{
    m_userInitiatedClose = true;
    emit userCloseRequested();   // до снятия туннеля: отложенные шаги восстановления должны быть отменены первыми
    closeConnection();
}

bool ConnectionUiController::takeUserInitiatedClose()
{
    const bool wasUser = m_userInitiatedClose;
    m_userInitiatedClose = false;

    return wasUser;
}

ErrorCode ConnectionUiController::getLastConnectionError()
{
    return m_connectionController->lastConnectionError();
}

void ConnectionUiController::onConnectionStateChanged(Vpn::ConnectionState state)
{
    // 21.12.2026: из какого состояния пришли — по нему оркестратор отличает ошибку поднимавшегося или работавшего
    // туннеля от ошибки, пришедшей при снятии туннеля либо повторно (см. errorAfterActiveState()).
    const Vpn::ConnectionState previous = m_state;
    const bool wasActive = previous == Vpn::ConnectionState::Connecting || previous == Vpn::ConnectionState::Connected
            || previous == Vpn::ConnectionState::Reconnecting || previous == Vpn::ConnectionState::Preparing;
#ifdef AMNEZIA_DESKTOP
    // 22.12.2026: при сбое из обработчиков протокола VLESS (упал tun2socks, занят TUN, не настроились маршруты)
    // протокол сначала сам снимает туннель и объявляет «отключено» и только потом — «ошибка». Такая ошибка тоже
    // пришла от туннеля, который поднимался или работал, хотя прямо перед ней стоит «отключено». Раньше она за
    // ошибку после активного состояния не считалась, и следующий путь сервера не пробовался: человек оставался
    // без связи при живом запасном пути. «Отключено» после «отключение» (туннель сняли человек или оркестратор)
    // сюда не относится.
    const bool errorFollowsDrop = previous == Vpn::ConnectionState::Disconnected && m_droppedFromActiveState;
    m_droppedFromActiveState = state == Vpn::ConnectionState::Disconnected && wasActive;
#endif
    m_state = state;

    m_isConnected = false;
    m_connectionStateText = tr("Connecting...");
    switch (state) {
    case Vpn::ConnectionState::Connected: {
        amnApp->networkManager()->clearConnectionCache();

        m_isConnectionInProgress = false;
        m_isConnected = true;
        m_connectionStateText = tr("Connected");
        break;
    }
    case Vpn::ConnectionState::Connecting: {
        m_isConnectionInProgress = true;
        break;
    }
    case Vpn::ConnectionState::Reconnecting: {
        m_isConnectionInProgress = true;
        m_connectionStateText = tr("Reconnecting...");
        break;
    }
    case Vpn::ConnectionState::Disconnected: {
        m_isConnectionInProgress = false;
        m_connectionStateText = tr("Connect");
        break;
    }
    case Vpn::ConnectionState::Disconnecting: {
        m_isConnectionInProgress = true;
        m_connectionStateText = tr("Disconnecting...");
        break;
    }
    case Vpn::ConnectionState::Preparing: {
        m_isConnectionInProgress = true;
        m_connectionStateText = tr("Preparing...");
        break;
    }
    case Vpn::ConnectionState::Error: {
        m_isConnectionInProgress = false;
        m_connectionStateText = tr("Connect");
#ifdef AMNEZIA_DESKTOP
        m_errorAfterActiveState = wasActive || errorFollowsDrop;
#else
        m_errorAfterActiveState = wasActive;
#endif
        emit connectionErrorOccurred(getLastConnectionError());
        m_errorAfterActiveState = false;
        break;
    }
    case Vpn::ConnectionState::Unknown: {
        m_isConnectionInProgress = false;
        m_connectionStateText = tr("Connect");
#ifdef AMNEZIA_DESKTOP
        m_errorAfterActiveState = wasActive || errorFollowsDrop;
#else
        m_errorAfterActiveState = wasActive;
#endif
        emit connectionErrorOccurred(getLastConnectionError());
        m_errorAfterActiveState = false;
        break;
    }
    }
    emit connectionStateChanged();
}

void ConnectionUiController::onTranslationsUpdated()
{
    onConnectionStateChanged(getCurrentConnectionState());
}

Vpn::ConnectionState ConnectionUiController::getCurrentConnectionState()
{
    return m_state;
}

QString ConnectionUiController::connectionStateText() const
{
    return m_connectionStateText;
}

// 29.12.2026: переключатель для входов помимо главной кнопки — это кнопка Start геймпада на Android
// (connectButtonClicked). Туннель поднят, поднимается или снимается — отключение как действие человека: раньше оно
// шло без отметки, и оркестратор мог принять его за обрыв. Иначе просьба подключить уходит оркестратору
// (CoreController::onUserConnectRequested), и он запрашивает конфигурацию у сервера. Раньше здесь через
// prepareConfig поднималась конфигурация, сохранённая при прошлом подключении, — без запроса к серверу, то есть
// без путей сервера, без сторожей и без событий.
void ConnectionUiController::toggleConnection()
{
    if (isConnectionInProgress() || isConnected()) {
        closeConnectionByUser();
        return;
    }
    emit userConnectRequested(true);
}

void ConnectionUiController::notifyConnectionBlocked(ErrorCode errorCode)
{
    if (errorCode == ErrorCode::LegacyApiV1NotSupportedError) {
        emit unsupportedConnectDrawerRequested();
        return;
    }

    if (errorCode == ErrorCode::NoInstalledContainersError) {
        emit noInstalledContainers();
        return;
    }

    emit connectionErrorOccurred(errorCode);
}

bool ConnectionUiController::isConnectionInProgress() const
{
    return m_isConnectionInProgress;
}

bool ConnectionUiController::isConnected() const
{
    return m_isConnected;
}

bool ConnectionUiController::isRevokeBlockedDuringActiveConnection(const QString &serverId, int containerIndex,
                                                                   const QString &clientId) const
{
    if (clientId.isEmpty() || (!isConnected() && !isConnectionInProgress())) {
        return false;
    }

    if (m_serversController->getDefaultServerId() != serverId) {
        return false;
    }

    if (static_cast<int>(m_serversController->getDefaultContainer(serverId)) != containerIndex) {
        return false;
    }

    const auto adminConfig = m_serversController->selfHostedAdminConfig(serverId);
    if (!adminConfig.has_value()) {
        return false;
    }

    const QString connectionClientId =
            adminConfig->containerConfig(static_cast<DockerContainer>(containerIndex)).protocolConfig.clientId();
    if (connectionClientId.isEmpty()) {
        return false;
    }

    return connectionClientId == clientId || connectionClientId.contains(clientId);
}
