#ifndef CONNECTIONUICONTROLLER_H
#define CONNECTIONUICONTROLLER_H

#include <QObject>

#include "core/controllers/connectionController.h"
#include "core/utils/errorCodes.h"
#include "core/utils/routeModes.h"
#include "core/utils/commonStructs.h"
#include "core/protocols/vpnProtocol.h"
#include "core/controllers/serversController.h"

class ConnectionUiController : public QObject
{
    Q_OBJECT

public:
    Q_PROPERTY(bool isConnected READ isConnected NOTIFY connectionStateChanged)
    Q_PROPERTY(bool isConnectionInProgress READ isConnectionInProgress NOTIFY connectionStateChanged)
    Q_PROPERTY(QString connectionStateText READ connectionStateText NOTIFY connectionStateChanged)

    explicit ConnectionUiController(ConnectionController* connectionController,
                                    ServersController* serversController,
                                    QObject *parent = nullptr);

    ~ConnectionUiController() = default;

    bool isConnected() const;
    bool isConnectionInProgress() const;
    QString connectionStateText() const;
    // Забирает отметку «отключение запросил пользователь», сбрасывая её: следующий разрыв,
    // если он случится сам по себе, снова будет считаться обрывом связи.
    bool takeUserInitiatedClose();
    // 21.12.2026: человек нажал «Отключить», и новой попытки с тех пор не было (отметку не забирает).
    bool userInitiatedClosePending() const { return m_userInitiatedClose; }
    // 21.12.2026: верно только внутри обработчика connectionErrorOccurred: ошибка пришла сменой состояния туннеля,
    // который поднимался или работал (а не отказом ещё до подъёма и не повтором прежнего состояния).
    bool errorAfterActiveState() const { return m_errorAfterActiveState; }
#ifdef AMNEZIA_DESKTOP
    // 22.12.2026: слой подключения сам снимает и поднимает тот же туннель (после сна или смены сети).
    bool isReconnecting() const { return m_state == Vpn::ConnectionState::Reconnecting; }
#endif

public slots:
    void toggleConnection();

    void openConnection();
    void closeConnection();
    // Отключение, которое запросил сам пользователь. Нужно, чтобы оркестратор отличал его
    // от обрыва связи: на обрыв он уходит на VLESS, а на осознанное «Отключить» — не лезет.
    void closeConnectionByUser();
    // 29.12.2026: просьба подключить от входа, который переключателем не является, — пункт «Connect» в трее.
    void requestConnectionByUser();

    bool isRevokeBlockedDuringActiveConnection(const QString &serverId, int containerIndex, const QString &clientId) const;

    ErrorCode getLastConnectionError();
    void onConnectionStateChanged(Vpn::ConnectionState state);

    void onTranslationsUpdated();

signals:
    void connectionStateChanged();
    // 21.12.2026: человек сам отключается (кнопка в окне, «Disconnect» в трее, выход из аккаунта). Оркестратор по
    // этому сигналу отменяет всё, что собиралось поднять туннель заново (запасной путь, уход на VLESS, другой сервер).
    void userCloseRequested();
    // 29.12.2026: человек просит подключить не главной кнопкой. toggled — просьба пришла от переключателя: если
    // попытка подключения уже ждёт ответа сервера, переключатель её отменяет. Вход, который переключателем не
    // является (пункт «Connect» в трее), идущую попытку не трогает. Что делать дальше, решает оркестратор.
    void userConnectRequested(bool toggled);

    void connectionErrorOccurred(ErrorCode errorCode);

    void connectButtonClicked();
    void preparingConfig();
    void prepareConfig();
    void unsupportedConnectDrawerRequested();
    void noInstalledContainers();

private:
    Vpn::ConnectionState getCurrentConnectionState();
    void notifyConnectionBlocked(ErrorCode errorCode);

    ConnectionController* m_connectionController;
    ServersController* m_serversController;

    bool m_isConnected = false;
    bool m_isConnectionInProgress = false;
    bool m_userInitiatedClose = false;
    bool m_errorAfterActiveState = false;
#ifdef AMNEZIA_DESKTOP
    // Нынешнее «отключено» пришло прямо из состояния, в котором туннель поднимался или работал, — без «отключение»
    // перед ним (см. onConnectionStateChanged()).
    bool m_droppedFromActiveState = false;
#endif
    QString m_connectionStateText = tr("Connect");

    Vpn::ConnectionState m_state;
};

#endif
