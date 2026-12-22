#ifndef VPNCONNECTION_H
#define VPNCONNECTION_H

#include <QObject>
#include <QMetaObject>
#include <QString>
#include <QScopedPointer>
#include <QRemoteObjectNode>
#include <QTimer>

#include <atomic>

#include "core/protocols/vpnProtocol.h"
#include "core/utils/errorCodes.h"
#include "core/utils/routeModes.h"
#include "core/utils/commonStructs.h"
#include "core/repositories/secureServersRepository.h"
#include "core/repositories/secureAppSettingsRepository.h"

#ifdef AMNEZIA_DESKTOP
#include "core/utils/ipcClient.h"
#endif

#ifdef Q_OS_ANDROID
#include "core/protocols/androidVpnProtocol.h"
#endif

using namespace amnezia;

class VpnConnection : public QObject
{
    Q_OBJECT

public:
    explicit VpnConnection(SecureServersRepository* serversRepository, SecureAppSettingsRepository* appSettingsRepository, QObject* parent = nullptr);
    ~VpnConnection() override;

    static QString bytesPerSecToText(quint64 bytes);

    ErrorCode lastError() const;
    Vpn::ConnectionState connectionState() const;

    QSharedPointer<VpnProtocol> vpnProtocol() const;

#ifdef AMNEZIA_DESKTOP
    // Ждёт, пока слой подключения закончит текущую операцию и все, что стоят за ней в очереди (см. m_operationQueue).
    // Вызывается из другого потока — при выходе из приложения, после запроса на отключение. false — не дождались.
    bool waitForOperationsFinished(int timeoutMs) const;
#endif

    const QString &remoteAddress() const;
    void addSitesRoutes(const QString &gw, amnezia::RouteMode mode);

#ifdef Q_OS_ANDROID
    void restoreConnection();
#endif

public slots:
    void setRepositories(SecureServersRepository* serversRepository, SecureAppSettingsRepository* appSettingsRepository);
    void connectToVpn(const QString &serverId, DockerContainer container, const QJsonObject &vpnConfiguration);
    void reconnectToVpn();
    void disconnectFromVpn();

    void onKillSwitchModeChanged(bool enabled);
    void disconnectSlots();

    void setConnectionState(Vpn::ConnectionState state);

#ifdef AMNEZIA_DESKTOP
    // 22.12.2026, срок рукопожатия AmneziaWG при переподключении. Оркестратору нужно на несколько секунд убрать
    // туннель, чтобы проверить связь с сервером обычной сетью, и затем вернуть его. Туннель останавливается, а слой
    // остаётся в «переподключении»: объект протокола и его конфигурация с уже определённым адресом сервера
    // сохраняются, окно и трей ничего не замечают. Только когда слой сам переподключает туннель и ничем не занят;
    // иначе ответ «нет». Итог — tunnelSuspendFinished(): true, когда протокол сообщил, что туннель снят.
    void suspendReconnectingTunnel();
    // Запустить остановленный так туннель снова — тот же объект протокола, как при обычном переподключении.
    // Итог — tunnelResumeFinished(): false, если туннелем уже распорядилась другая операция либо запуск не удался.
    void resumeReconnectingTunnel();

#endif
signals:
    void bytesChanged(quint64 receivedBytes, quint64 sentBytes);
    void connectionStateChanged(Vpn::ConnectionState state);
    void vpnProtocolError(amnezia::ErrorCode error);

    void serviceIsNotReady();
#ifdef AMNEZIA_DESKTOP
    void tunnelSuspendFinished(bool suspended);
    void tunnelResumeFinished(bool resumed);
#endif

protected slots:
    void onBytesChanged(quint64 receivedBytes, quint64 sentBytes);
    void onConnectionStateChanged(Vpn::ConnectionState state);

protected:
    QSharedPointer<VpnProtocol> m_vpnProtocol;

private:
    SecureServersRepository* m_serversRepository;
    SecureAppSettingsRepository* m_appSettingsRepository;

    QJsonObject m_vpnConfiguration;
    QJsonObject m_routeMode;
    QString m_remoteAddress;

    // Only for iOS for now, check counters
    QTimer m_checkTimer;

#ifdef Q_OS_ANDROID
   AndroidVpnProtocol* androidVpnProtocol = nullptr;

   AndroidVpnProtocol* createDefaultAndroidVpnProtocol();
   void createAndroidConnections();
#endif

   Vpn::ConnectionState m_connectionState;
   // 21.12.2026: ошибка, которую вернул start() протокола (служба не отвечает, ядро не запустилось). Протокол её
   // у себя не записывает, поэтому lastError() раньше отдавал неинициализированное поле протокола — в окне ошибки
   // стояло случайное число. Читается из потока интерфейса, пишется в потоке подключения.
   std::atomic<ErrorCode> m_startError { ErrorCode::NoError };

#ifdef AMNEZIA_DESKTOP
   // Очередь операций (только настольная сборка со службой). Подключение, отключение и переподключение ждут
   // ответов службы, а каждое такое ожидание крутит вложенный цикл событий — в нём раньше могла начаться следующая
   // операция, не дожидаясь конца текущей: новое подключение внутри ещё идущего отключения, отключение внутри
   // обработки «подключено» и так далее. Теперь операция, пришедшая, пока слой занят, встаёт в очередь и
   // выполняется после того, как текущая закончится полностью. Порядок запросов сохраняется.
   struct QueuedOperation
   {
       enum class Kind { Connect, Disconnect, Reconnect };
       Kind kind = Kind::Disconnect;
       QString serverId;
       DockerContainer container = DockerContainer::None;
       QJsonObject vpnConfiguration;
   };
   // Отмечает на время своей жизни, что слой занят: идёт операция либо обработка состояния.
   class OperationScope
   {
   public:
       explicit OperationScope(VpnConnection *connection);
       ~OperationScope();
       OperationScope(const OperationScope &) = delete;
       OperationScope &operator=(const OperationScope &) = delete;

   private:
       VpnConnection *m_connection;
   };

   QList<QueuedOperation> m_operationQueue;
   int m_operationDepth = 0;              // сколько операций и обработок состояния этого слоя сейчас на стеке потока
   bool m_disconnectRunning = false;      // на стеке — отключение: второе такое же, пришедшее следом, не нужно
   bool m_drainScheduled = false;
   bool m_dispatchingFromQueue = false;   // очередь вызывает операцию, чей черёд настал: в очередь её больше не ставить
   // Туннель остановлен по просьбе оркестратора на время проверки связи (см. suspendReconnectingTunnel()).
   bool m_tunnelSuspended = false;
   quint64 m_suspendCount = 0;            // номер остановки: страховочный запуск относится только к своей
   // Слой свободен: ничего не выполняется и очередь пуста. Читается из потока окна при выходе из приложения.
   std::atomic<bool> m_operationsIdle { true };

   bool enqueueIfBusy(const QueuedOperation &operation);   // true — операция поставлена в очередь либо не нужна
   // В очереди уже стоит «отключить» или новое «подключить»: итог текущей попытки (ошибка запуска, «подключено»)
   // окну показывать незачем — следующая операция сама объявит новое состояние.
   bool supersededByQueuedOperation() const;
   void scheduleOperationQueue();
   void runOperationQueue();
#endif

   void createProtocolConnections();

   void appendSplitTunnelingConfig();
   void appendKillSwitchConfig();
};

#endif // VPNCONNECTION_H
