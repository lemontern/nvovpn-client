#include "xrayleftovers.h"

#include <QByteArray>
#include <QDebug>
#include <QTimer>

#include <cstddef>

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <iphlpapi.h>
#endif

namespace {

// Состояния соединения в таблице TCP системы (MIB_TCP_STATE): значения из документации Windows.
const unsigned long kTcpStateClosed = 1;
const unsigned long kTcpStateListen = 2;
const unsigned long kTcpStateTimeWait = 11;
const unsigned long kTcpStateDeleteTcb = 12;

} // namespace

XrayLeftovers::XrayLeftovers(Sweep sweep, const QList<int> &followUpDelaysMs)
    : m_sweep(sweep), m_delaysMs(followUpDelaysMs)
{
}

void XrayLeftovers::coreStarting()
{
    if (m_armed) {
        qDebug() << "[xray] leftover connections: a new core is starting, follow-up sweeps are cancelled";
    }
    ++m_generation;
    m_armed = false;
}

void XrayLeftovers::coreStopped()
{
    ++m_generation;
    m_step = 0;
    sweepNow();
    scheduleNext();
}

void XrayLeftovers::sweepNow()
{
    if (m_sweep == nullptr) {
        return;
    }
    const Result result = m_sweep();
    qDebug() << "[xray] leftover connections sweep" << m_step << ": closed" << result.closed << "failed" << result.failed;
    if (result.closed > 0) {
        qInfo() << "[xray] connections left by the stopped core were closed:" << result.closed;
    }
    if (result.failed > 0) {
        // Отказ бывает и безобидным: соединение успело закрыться само между чтением таблицы и вызовом закрытия.
        // Настоящая неудача (нет прав и т. п.) видна по тому, что закрыть не удалось ни одного.
        qWarning() << "[xray] connections left by the stopped core that were not closed (refused or already gone):"
                   << result.failed << "last error" << result.error;
    }
    if (result.tableError != 0) {
        qWarning() << "[xray] the TCP table could not be read, connections left by the stopped core stay: error"
                   << result.tableError;
    }
}

void XrayLeftovers::scheduleNext()
{
    if (m_step >= m_delaysMs.size()) {
        m_armed = false;
        return;
    }
    m_armed = true;
    const quint64 generation = m_generation;
    QTimer::singleShot(m_delaysMs.at(m_step), &m_timerContext, [this, generation]() {
        if (generation != m_generation) {
            return;   // с тех пор ядро запустили или остановили заново: эта цепочка проходов закончена
        }
        ++m_step;
        sweepNow();
        scheduleNext();
    });
}

bool XrayLeftovers::isLeftover(unsigned long owningPid, unsigned long thisPid, unsigned long state, quint32 remoteAddr)
{
    if (owningPid != thisPid) {
        return false;
    }
    if (state == kTcpStateClosed || state == kTcpStateListen || state == kTcpStateTimeWait || state == kTcpStateDeleteTcb) {
        return false;
    }
    // Адрес лежит в сетевом порядке байтов: первый байт в памяти — первое число адреса.
    const unsigned char firstOctet = reinterpret_cast<const unsigned char *>(&remoteAddr)[0];
    return firstOctet != 127 && firstOctet != 0;   // не этот компьютер и не пустой адрес
}

XrayLeftovers::Result XrayLeftovers::closeTcpConnectionsOfThisProcess()
{
    Result result;
#ifdef _WIN32
    static_assert(MIB_TCP_STATE_CLOSED == 1 && MIB_TCP_STATE_LISTEN == 2 && MIB_TCP_STATE_TIME_WAIT == 11
                          && MIB_TCP_STATE_DELETE_TCB == 12,
                  "MIB_TCP_STATE values differ from the ones isLeftover() relies on");

    QByteArray buffer;
    ULONG size = 0;
    DWORD status = GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
    for (int attempt = 0; status == ERROR_INSUFFICIENT_BUFFER && attempt < 4; ++attempt) {
        size += 4096;   // запас: между двумя вызовами таблица могла вырасти
        buffer.resize(static_cast<qsizetype>(size));
        status = GetExtendedTcpTable(buffer.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
    }
    if (status != NO_ERROR) {
        result.tableError = status;
        return result;
    }
    const qsizetype headerSize = static_cast<qsizetype>(offsetof(MIB_TCPTABLE_OWNER_PID, table));
    if (buffer.size() < headerSize) {
        return result;   // таблица пуста
    }
    const MIB_TCPTABLE_OWNER_PID *table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID *>(buffer.constData());
    const qsizetype fits = (buffer.size() - headerSize) / static_cast<qsizetype>(sizeof(MIB_TCPROW_OWNER_PID));
    const qsizetype rows = qMin(static_cast<qsizetype>(table->dwNumEntries), fits);
    const DWORD thisPid = GetCurrentProcessId();
    for (qsizetype i = 0; i < rows; ++i) {
        const MIB_TCPROW_OWNER_PID &row = table->table[i];
        if (!isLeftover(row.dwOwningPid, thisPid, row.dwState, row.dwRemoteAddr)) {
            continue;
        }
        // Соединение задаётся парой адресов и портов — так, как оно записано в таблице. У порта значимы только
        // младшие 16 бит, старшие в таблице могут быть мусором.
        MIB_TCPROW entry = {};
        entry.dwState = MIB_TCP_STATE_DELETE_TCB;
        entry.dwLocalAddr = row.dwLocalAddr;
        entry.dwLocalPort = row.dwLocalPort & 0xFFFF;
        entry.dwRemoteAddr = row.dwRemoteAddr;
        entry.dwRemotePort = row.dwRemotePort & 0xFFFF;
        const DWORD closed = SetTcpEntry(&entry);
        if (closed == NO_ERROR) {
            ++result.closed;
        } else {
            ++result.failed;
            result.error = closed;
        }
    }
#endif
    return result;
}
