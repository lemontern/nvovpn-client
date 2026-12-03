#ifndef IPCSESSIONWATCH_H
#define IPCSESSIONWATCH_H

// NvoVPN. Служба следит, подключено ли к ней приложение.
//
// Туннель, маршруты, DNS и фильтры живут в службе, а управляет ими приложение. Если приложение исчезло,
// не отключив VPN (его завершили, пользователь вышел из учётной записи, компьютер выключили с быстрым
// запуском), всё это оставалось в службе: новое приложение о старом туннеле не знает, и подключение
// заканчивалось ошибкой. Поэтому, когда закрывается последнее соединение приложения со службой, служба
// сама снимает оставленное.
//
// Правила:
//  * пока открыто хотя бы одно соединение приложения (главный канал, канал запущенного процесса, канал
//    демона туннеля), ничего не происходит; сон и пробуждение компьютера соединений не рвут;
//  * закрылось последнее соединение — короткая пауза, затем снятие;
//  * в паузу подключился тот же процесс (тот же pid) — снятие отменяется;
//  * в паузу подключился другой экземпляр приложения — снятие выполняется сразу, до начала работы с ним.
//
// Здесь только учёт соединений, на чистом Qt. Что именно снимать, задаёт служба через setReleaseHandler(),
// см. LocalServer::releaseAbandonedSession().

#include <QCoreApplication>
#include <QHash>
#include <QLocalSocket>
#include <QObject>
#include <QString>
#include <QTimer>

#include <functional>
#include <utility>

namespace amnezia {

class IpcSessionWatch : public QObject
{
public:
    using ReleaseHandler = std::function<void(const QString &reason)>;

    // Пауза между закрытием последнего соединения и снятием, мс.
    static constexpr int defaultGraceMs = 1000;

    explicit IpcSessionWatch(QObject *parent = nullptr) : QObject(parent)
    {
        m_grace.setSingleShot(true);
        m_grace.setInterval(defaultGraceMs);
        QObject::connect(&m_grace, &QTimer::timeout, this,
                         [this]() { release(QStringLiteral("the application is gone")); });
    }

    // Один наблюдатель на службу; живёт, пока живо приложение Qt.
    static IpcSessionWatch &instance()
    {
        static IpcSessionWatch *watch = new IpcSessionWatch(QCoreApplication::instance());
        return *watch;
    }

    void setReleaseHandler(ReleaseHandler handler) { m_release = std::move(handler); }
    void setGraceMs(int msecs) { m_grace.setInterval(msecs); }

    // Вызывается для каждого принятого доверенного соединения до того, как оно начнёт обслуживаться.
    // pid — процесс на другом конце канала; 0, если узнать не удалось.
    void clientConnected(QLocalSocket *socket, qint64 pid)
    {
        if (!socket) {
            return;
        }

        if (m_grace.isActive()) {
            m_grace.stop();
            if (pid == 0 || pid != m_lastPid) {
                // Прежнее приложение ушло, подключается другой экземпляр: остатки снимаем до работы с ним.
                release(QStringLiteral("another application instance connected"));
            }
            // Иначе вернулся тот же процесс: ничего не трогаем.
        }

        m_clients.insert(socket, pid);
        QObject::connect(socket, &QLocalSocket::disconnected, this, [this, socket]() { clientGone(socket); });
        QObject::connect(socket, &QObject::destroyed, this, [this, socket]() { clientGone(socket); });

        if (socket->state() == QLocalSocket::UnconnectedState) {
            // Соединение закрылось раньше, чем мы успели его учесть: сигнала disconnected уже не будет.
            clientGone(socket);
        }
    }

    int clientCount() const { return static_cast<int>(m_clients.size()); }
    bool releasePending() const { return m_grace.isActive(); }

private:
    void clientGone(QObject *socket)
    {
        const auto it = m_clients.constFind(socket);
        if (it == m_clients.constEnd()) {
            return; // уже учтено: disconnected и destroyed приходят оба
        }
        const qint64 pid = it.value();
        m_clients.erase(it);

        if (m_clients.isEmpty()) {
            m_lastPid = pid;
            m_grace.start();
        }
    }

    void release(const QString &reason)
    {
        if (m_release) {
            m_release(reason);
        }
    }

    QHash<QObject *, qint64> m_clients;
    QTimer m_grace;
    qint64 m_lastPid = 0;
    ReleaseHandler m_release;
};

} // namespace amnezia

#endif // IPCSESSIONWATCH_H
