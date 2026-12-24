#include "ipcTrustedTransport.h"

#include <QAtomicInt>
#include <QAtomicInteger>
#include <QDebug>
#include <QElapsedTimer>

#ifdef Q_OS_WIN
    #include "ipcpipeowner.h"
#endif

namespace {
// Сколько подключений приложения к каналам службы (во всех потоках) сейчас стоит в отказе «канал не службы».
QAtomicInt s_foreignConnections;
// Когда служба ответила, что имя канала процесса занято другой программой: показание часов processClockMs();
// 0 — отметки нет.
QAtomicInteger<qint64> s_processChannelTakenAt;
// Сколько отметка действует, мс. Ответ службы и вопрос «каким кодом сообщить об отказе» идут подряд, в одном
// вызове; если отметку вовремя не забрали (подключение успели отменить), к следующей неудаче она не относится.
constexpr qint64 processChannelTakenLifetimeMs = 2000;

// Монотонные часы процесса, мс; всегда больше нуля.
qint64 processClockMs()
{
    static const QElapsedTimer clock = []() {
        QElapsedTimer timer;
        timer.start();
        return timer;
    }();
    return clock.elapsed() + 1;
}

#ifdef Q_OS_WIN
// Способы подключения регистрируются один раз, до первого подключения. Инициализация статической переменной в
// функции выполняется один раз и безопасна при вызове из нескольких потоков (у приложения по соединению с
// главным каналом на поток).
void registerTransports()
{
    static const bool registered = []() {
        qRegisterRemoteObjectsClient<amnezia::TrustedLocalClientIo>(QStringLiteral("nvolocal"));
        qRegisterRemoteObjectsClient<amnezia::TrustedLocalOnceClientIo>(QStringLiteral("nvolocalonce"));
        return true;
    }();
    Q_UNUSED(registered)
}
#endif
}

namespace amnezia {

bool ipcForeignChannelSeen()
{
    return s_foreignConnections.loadRelaxed() > 0;
}

void ipcNoteProcessChannelTaken(bool taken)
{
    s_processChannelTakenAt.storeRelaxed(taken ? processClockMs() : 0);
}

bool ipcTakeProcessChannelTaken()
{
    const qint64 notedAt = s_processChannelTakenAt.fetchAndStoreRelaxed(0);
    return notedAt != 0 && processClockMs() - notedAt <= processChannelTakenLifetimeMs;
}

QUrl ipcClientUrl(const QString &channelName)
{
#ifdef Q_OS_WIN
    registerTransports();
    return QUrl(QStringLiteral("nvolocal:") + channelName);
#else
    return QUrl(QStringLiteral("local:") + channelName);
#endif
}

QUrl ipcProcessChannelUrl(const QString &channelName)
{
#ifdef Q_OS_WIN
    registerTransports();
    return QUrl(QStringLiteral("nvolocalonce:") + channelName);
#else
    return QUrl(QStringLiteral("local:") + channelName);
#endif
}

#ifdef Q_OS_WIN

TrustedLocalClientIo::TrustedLocalClientIo(QObject *parent)
    : QtROClientIoDevice(parent), m_socket(new QLocalSocket(this))
{
    // Данные из чужого канала не разбираются: уведомление о них дальше не передаётся.
    QObject::connect(m_socket, &QLocalSocket::readyRead, this, [this]() {
        if (!m_refused) {
            emit readyRead();
        }
    });
    QObject::connect(m_socket, &QLocalSocket::errorOccurred, this,
                     [this](QLocalSocket::LocalSocketError error) { onError(error); });
    QObject::connect(m_socket, &QLocalSocket::stateChanged, this,
                     [this](QLocalSocket::LocalSocketState state) { onStateChanged(state); });
}

TrustedLocalClientIo::~TrustedLocalClientIo()
{
    if (m_foreign) {
        m_foreign = false;
        s_foreignConnections.deref();
    }
    close();
}

QIODevice *TrustedLocalClientIo::connection() const
{
    return m_socket;
}

void TrustedLocalClientIo::doClose()
{
    if (m_socket->isOpen()) {
        QObject::connect(m_socket, &QLocalSocket::disconnected, this, &QObject::deleteLater);
        m_socket->disconnectFromServer();
    } else {
        this->deleteLater();
    }
}

void TrustedLocalClientIo::doDisconnectFromServer()
{
    m_socket->disconnectFromServer();
}

void TrustedLocalClientIo::connectToServer()
{
    if (isOpen()) {
        return;
    }
    if (m_singleConnection && m_wasConnected) {
        return;     // канал процесса: служба принимала одно подключение, и оно уже было
    }
    if (!channelAcceptsConnections()) {
        // Канал есть, но свободных экземпляров у него нет: не подключаемся, попытка повторится. Один такой ответ
        // ещё ничего не значит — в момент, когда служба открывает канал, её первый экземпляр уже есть, а
        // остальных ещё нет. Второй подряд — это не канал службы.
        if (++m_busyChecks >= 2) {
            setForeign(true, QStringLiteral("the channel exists but has no free instances (the service always has them)"));
        }
        emit shouldReconnect(this);
        return;
    }
    m_busyChecks = 0;
    m_lastAttemptRefused = false;       // новая попытка: её ошибки относятся уже к ней
    m_socket->connectToServer(url().path());
}

bool TrustedLocalClientIo::isOpen() const
{
    return !isClosing()
            && (m_socket->state() == QLocalSocket::ConnectedState || m_socket->state() == QLocalSocket::ConnectingState);
}

void TrustedLocalClientIo::write(const QByteArray &data)
{
    if (!m_refused) {
        QtROClientIoDevice::write(data);
    }
}

void TrustedLocalClientIo::write(const QByteArray &data, qint64 size)
{
    if (!m_refused) {
        QtROClientIoDevice::write(data, size);
    }
}

bool TrustedLocalClientIo::channelIsTrusted(QString *reason)
{
    return ipcPipeOwnerIsTrusted(m_socket, reason);
}

bool TrustedLocalClientIo::channelAcceptsConnections()
{
    return ipcPipeAcceptsConnections(url().path());
}

// Отказ от канала и его снятие: учёт для сообщения человеку и по строке в журнале на каждую перемену.
void TrustedLocalClientIo::setForeign(bool foreign, const QString &reason)
{
    if (foreign == m_foreign) {
        return;
    }
    m_foreign = foreign;
    if (foreign) {
        s_foreignConnections.ref();
        qCritical().noquote() << "IPC: the service channel" << url().path() << "is not used:" << reason;
    } else {
        s_foreignConnections.deref();
        qInfo().noquote() << "IPC: the service channel" << url().path() << "is no longer refused";
    }
}

void TrustedLocalClientIo::closeRefused()
{
    if (!m_closePending) {
        return;     // за это время подключение сменилось своим каналом
    }
    m_closePending = false;
    if (m_refused && m_socket->state() != QLocalSocket::UnconnectedState) {
        m_socket->abort();
    }
    // Повторить попытку позже, как при недоступной службе. На Windows это уведомление при закрытии уже ушло из
    // onStateChanged() (сокет проходит состояние «закрывается»), на других системах — нет; повтор безвреден.
    emit shouldReconnect(this);
}

void TrustedLocalClientIo::onError(QLocalSocket::LocalSocketError error)
{
    switch (error) {
    case QLocalSocket::SocketAccessError:
        // Канал с этим именем есть, но подключиться к нему приложению не дают. Канал службы открыт для всех
        // программ — значит, это не он. Штатный способ Qt после такой ошибки попыток не повторяет; здесь
        // повторяем, иначе приложение осталось бы без службы до перезапуска, даже когда чужой канал исчезнет.
        setForeign(true, QStringLiteral("access to the channel is denied (the service lets every program connect)"));
        emit setError(QRemoteObjectNode::SocketAccessError);
        emit shouldReconnect(this);
        break;
    case QLocalSocket::ServerNotFoundError:
    case QLocalSocket::UnknownSocketError:
    case QLocalSocket::PeerClosedError:
    case QLocalSocket::ConnectionError:
    case QLocalSocket::ConnectionRefusedError:
        // Службы нет либо соединение оборвалось: подождать и попробовать снова. (Штатный способ Qt на Windows
        // после ConnectionError попыток не повторяет; здесь повторяем по той же причине, что и выше.) Если это
        // не ошибка на подключении, от которого уже отказались, канал больше не считается чужим. (На Windows
        // ошибка приходит после уведомления «подключения больше нет», поэтому смотрим не на текущее
        // подключение, а на исход последней попытки.)
        if (!m_lastAttemptRefused) {
            setForeign(false);
        }
        emit shouldReconnect(this);
        break;
    default:
        break;
    }
}

void TrustedLocalClientIo::onStateChanged(QLocalSocket::LocalSocketState state)
{
    if (state == QLocalSocket::ClosingState && !isClosing()) {
        m_socket->abort();
        emit shouldReconnect(this);
    }

    if (state == QLocalSocket::ConnectedState) {
        // Подключение только что установлено: по нему ещё ничего не прочитано и не записано.
        QString reason;
        if (!channelIsTrusted(&reason)) {
            setForeign(true, reason);
            // С этого места по подключению ничего не читается и не пишется. Закрывается оно не отсюда, а из цикла
            // событий: это уведомление приходит из середины подключения сокета, и закрывать сокет прямо в нём
            // нельзя.
            m_refused = true;
            m_lastAttemptRefused = true;
            m_closePending = true;
            QMetaObject::invokeMethod(this, [this]() { closeRefused(); }, Qt::QueuedConnection);
            return;
        }

        m_refused = false;
        m_lastAttemptRefused = false;
        m_closePending = false;
        m_wasConnected = true;
        setForeign(false);
        initializeDataStream();
    }
}

#endif // Q_OS_WIN

} // namespace amnezia
