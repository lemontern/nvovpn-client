#ifndef IPCTRUSTEDTRANSPORT_H
#define IPCTRUSTEDTRANSPORT_H

// NvoVPN. Подключение приложения к каналам службы с проверкой, чей это канал (Windows).
//
// Главный канал службы и каналы процессов приложение открывает через Qt Remote Objects. Штатный способ
// («local:») подключается к любому каналу с нужным именем и сразу начинает обмен. Здесь — свой способ
// («nvolocal:»): тот же локальный сокет, но сразу после подключения, до первого чтения и первой записи,
// проверяется владелец канала (ipc/ipcpipeowner.h). Канал создан не системой и не администраторами — по нему
// ничего не читается и не пишется, подключение закрывается, попытка повторяется, как при недоступной службе.
// Так проверяется каждое подключение, включая повторные после перезапуска службы. К каналу, у которого нет
// свободных экземпляров, приложение не подключается вовсе: у службы они есть всегда, а QLocalSocket ждал бы
// свободного экземпляра до пяти секунд, останавливая окно.
//
// Вне Windows адреса остаются штатными («local:»), и этот способ не используется.

#include <QString>
#include <QUrl>

#ifdef Q_OS_WIN
    #include <QLocalSocket>
    #include <QtRemoteObjects/qconnectionfactories.h>
#endif

namespace amnezia {

// Адрес главного канала службы для QRemoteObjectNode::connectToNode(). channelName — имя из ipc.h.
QUrl ipcClientUrl(const QString &channelName);

// Адрес канала процесса. Такой канал служба открывает для одного подключения (ipc/ipcserver.cpp), поэтому на
// Windows приложение подключается к нему один раз и заново не подключается: повторная попытка не удалась бы,
// а после перезапуска службы, когда номера каналов идут заново, могла бы занять канал другого процесса.
QUrl ipcProcessChannelUrl(const QString &channelName);

// true — сейчас хотя бы одно подключение приложения к каналам службы стоит в отказе: канал с нужным именем
// есть, но это не канал службы (его создала другая программа, он не принимает подключений или не пускает
// приложение). Нужно, чтобы назвать человеку причину вместо общей «ошибки службы».
bool ipcForeignChannelSeen();

// Служба ответила, что имя канала процесса занято другой программой (ipc.h, ipcProcessChannelNameTaken): тот же
// случай, но замечает его служба, а не приложение. Отметка одноразовая и недолгая: её забирает ближайший вопрос
// «каким кодом сообщить об отказе службы» (IpcClient::serviceFailureCode); если его не было, она снимается
// следующей просьбой создать процесс, а через две секунды перестаёт действовать сама.
void ipcNoteProcessChannelTaken(bool taken);
bool ipcTakeProcessChannelTaken();

#ifdef Q_OS_WIN
// Повторяет штатный LocalClientIo из Qt Remote Objects (qconnection_local_backend.cpp, Qt 6.10.1) и добавляет
// проверку канала в момент подключения.
class TrustedLocalClientIo : public QtROClientIoDevice
{
public:
    explicit TrustedLocalClientIo(QObject *parent = nullptr);
    ~TrustedLocalClientIo() override;

    QIODevice *connection() const override;
    void connectToServer() override;
    bool isOpen() const override;
    // По каналу, от которого приложение отказалось, ничего не отправляется.
    void write(const QByteArray &data) override;
    void write(const QByteArray &data, qint64 size) override;

protected:
    void doClose() override;
    void doDisconnectFromServer() override;
    // Можно ли пользоваться каналом, к которому только что подключились, и есть ли у канала свободный
    // экземпляр. Отдельными методами — чтобы проверки можно было подменить на стенде.
    virtual bool channelIsTrusted(QString *reason);
    virtual bool channelAcceptsConnections();
    // Подключаться только один раз (канал процесса).
    void setSingleConnection(bool single) { m_singleConnection = single; }

    QLocalSocket *m_socket;

private:
    void onError(QLocalSocket::LocalSocketError error);
    void onStateChanged(QLocalSocket::LocalSocketState state);
    void closeRefused();
    void setForeign(bool foreign, const QString &reason = QString());

    bool m_refused = false;             // подключение — к чужому каналу: не читаем и не пишем (до своего канала)
    bool m_closePending = false;        // его закрытие поставлено в очередь событий
    bool m_lastAttemptRefused = false;  // последняя попытка подключения кончилась отказом от канала
    bool m_foreign = false;             // это подключение учтено в счётчике отказов (ipcForeignChannelSeen)
    bool m_singleConnection = false;
    bool m_wasConnected = false;        // своё подключение уже было
    int m_busyChecks = 0;               // сколько раз подряд у канала не оказалось свободного экземпляра
};

// То же для канала процесса: одно подключение.
class TrustedLocalOnceClientIo : public TrustedLocalClientIo
{
public:
    explicit TrustedLocalOnceClientIo(QObject *parent = nullptr) : TrustedLocalClientIo(parent)
    {
        setSingleConnection(true);
    }
};
#endif

} // namespace amnezia

#endif // IPCTRUSTEDTRANSPORT_H
