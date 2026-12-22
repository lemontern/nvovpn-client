#include "xray.h"
#include "xrayconfigguard.h"
#include "core/utils/networkUtilities.h"
#ifdef Q_OS_MAC
#include "router_mac.h"
#endif

#include <QDebug>
#include <QNetworkInterface>
#include <QCoreApplication>
#include <amnezia_xray.h>
#include <qdebug.h>

#ifdef Q_OS_DARWIN
    #include <arpa/inet.h>
    #include <cerrno>
    #include <cstddef>
    #include <cstdint>
    #include <cstring>
    #include <ifaddrs.h>
    #include <net/if.h>
    #include <netinet/in.h>
    #include <netinet/ip.h>
    #include <sys/socket.h>
#endif
#ifdef Q_OS_WIN
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include "xrayleftovers.h"
#endif
#ifdef Q_OS_LINUX
    #include <sys/socket.h>
    #include "xray_defs.h"
#endif
#ifdef Q_OS_WIN

namespace {

// NvoVPN: уборка соединений, которые остановленное ядро оставило открытыми (см. xrayleftovers.h). Создаётся при
// первом обращении — в потоке службы — и не разрушается: к объекту привязаны таймеры повторных проходов.
XrayLeftovers &coreLeftovers()
{
    static XrayLeftovers *const leftovers = new XrayLeftovers;
    return *leftovers;
}

} // namespace
#endif

bool Xray::startXray(const QString &cfg)
{
    qDebug() << "Xray::startXray()";
    QString rejectReason;
    QByteArray bytes = amnezia::guardedXrayConfig(cfg, &rejectReason);
    if (bytes.isEmpty()) {
        qCritical() << "[xray] config rejected:" << rejectReason;
        return false;
    }

    // NvoVPN: адрес сервера из конфига — на Windows по маршруту до него выбирается исходящий интерфейс.
    const QHostAddress serverAddress(amnezia::xrayguard::firstOutboundAddress(bytes));
    const auto gatewayAndIface = NetworkUtilities::getGatewayAndIface(serverAddress);
    const QString defaultGateway = gatewayAndIface.first;
    const QNetworkInterface defaultIface = gatewayAndIface.second;
#ifdef Q_OS_LINUX
    m_defaultIfaceName = defaultIface.name().toUtf8();
#else
    m_defaultIfaceIdx = defaultIface.index();
#endif
    if (defaultIface.index() > 0) {
        qDebug() << "[xray] using uplink interface:" << defaultIface.name() << "(" << defaultIface.index() << ")";
    }

#ifdef Q_OS_WIN
    // NvoVPN: индекс для привязки сокетов берётся прямо из таблицы маршрутов: он не зависит от того, есть ли
    // у интерфейса адрес шлюза (PPPoE, модем) и описан ли интерфейс в Qt.
    if (const int routedIdx = NetworkUtilities::uplinkIndexTo(serverAddress); routedIdx > 0) {
        m_defaultIfaceIdx = routedIdx;
    }
    if (m_defaultIfaceIdx > 0) {
        qInfo() << "[xray] outbound sockets are bound to interface index" << m_defaultIfaceIdx;
    } else {
        qWarning() << "[xray] uplink interface is unknown, outbound sockets are not bound";
    }
#endif

#ifdef Q_OS_MAC
    m_uplinkIfaceName = defaultIface.name();
    m_uplinkGateway = defaultGateway;
    if (!m_uplinkIfaceName.isEmpty()) {
        const bool installed = RouterMac::Instance().routeAddXray(m_uplinkIfaceName, m_uplinkGateway);
        if (!installed) {
            qWarning() << "[xray] failed to install xray routes on" << m_uplinkIfaceName;
        }
    }
#endif

    if (auto err = amnezia_xray_setsockcallback(ctxSockCallback, this); err != nullptr) {
        qDebug() << "[xray] sockopt failed: " << err;
        amnezia_xray_free(err);
        return false;
    }

    amnezia_xray_setloghandler(ctxLogHandler, this);

    if (auto err = amnezia_xray_configure(bytes.data()); err != nullptr) {
        qDebug() << "[xray] configuration failed: " << err;
        amnezia_xray_free(err);
        return false;
    }
    // NvoVPN: с этого мига в ядре есть экземпляр, и закрыть его может только остановка — в том числе когда запуск
    // ниже не удался: ядро запускает свои части по очереди и при ошибке оставляет уже запущенные работать.
    m_coreOpened = true;
#ifdef Q_OS_WIN
    // Новое ядро сейчас начнёт открывать свои соединения: повторные проходы уборки после прежней остановки
    // прекращаются, иначе они закрыли бы и их.
    coreLeftovers().coreStarting();
#endif

    if (auto err = amnezia_xray_start(); err != nullptr) {
        qDebug() << "[xray] failed to start: " << err;
        amnezia_xray_free(err);
        return false;
    }

    return true;
}

bool Xray::stopXray()
{
    qDebug() << "Xray::stopXray()";
    bool success = true;
    if (!m_coreOpened) {
        // NvoVPN: закрывать нечего — экземпляр уже закрыт либо его не создавали. Приложение на одно отключение зовёт
        // остановку до трёх раз; раньше ядро на повторные вызовы закрывало уже закрытый экземпляр заново и отвечало
        // ошибкой, служба возвращала «не удалось», и в журнале приложения появлялось «Failed to stop xray» —
        // неотличимо от настоящей неудачи.
        qDebug() << "[xray] no core instance is open, nothing to stop";
    } else {
        // Один вызов на один экземпляр, каков бы ни был ответ: ядро закрывает все свои части за один проход, и
        // повторный вызов этого не улучшит.
        m_coreOpened = false;
        if (auto err = amnezia_xray_stop(); err != nullptr) {
            qWarning() << "[xray] the core reported an error while stopping:" << err;
            amnezia_xray_free(err);
            success = false;
        }
#ifdef Q_OS_WIN
        // Остановка закрывает только экземпляр ядра: соединения с сервером, которые оно держало открытыми, живут
        // до своих таймаутов (около полутора минут) и при частых переподключениях копятся — и в службе, и висящими
        // сеансами на сервере. Закрываем их: сразу и ещё несколько раз, пока не запущено новое ядро. Делаем это при
        // любом ответе ядра на остановку: оставшимся соединениям жить незачем.
        coreLeftovers().coreStopped();
#endif
    }

#ifdef Q_OS_MAC
    if (!m_uplinkIfaceName.isEmpty()) {
        RouterMac::Instance().routeDeleteXray(m_uplinkIfaceName, m_uplinkGateway);
    }
    m_uplinkIfaceName.clear();
    m_uplinkGateway.clear();
#endif

    return success;
}

void Xray::logHandler(char* str)
{
    QMetaObject::invokeMethod(qApp, [str = QString::fromUtf8(str)] {
        qDebug() << "[xray]" << str;
    }, Qt::QueuedConnection);
}

void Xray::sockCallback(uintptr_t fd)
{
#ifdef Q_OS_MAC
    if (m_defaultIfaceIdx > 0) {
        setsockopt(fd, IPPROTO_IP, IP_BOUND_IF, &m_defaultIfaceIdx, sizeof(m_defaultIfaceIdx));
        setsockopt(fd, IPPROTO_IPV6, IPV6_BOUND_IF, &m_defaultIfaceIdx, sizeof(m_defaultIfaceIdx));
    }
#endif
#ifdef Q_OS_WIN
    if (DWORD idx = m_defaultIfaceIdx; idx > 0) {
        setsockopt(fd, IPPROTO_IPV6, IPV6_UNICAST_IF, reinterpret_cast<char *>(&idx), sizeof(idx));
        idx = htonl(idx); // IP_UNICAST_IF expects index in network byte order
        setsockopt(fd, IPPROTO_IP, IP_UNICAST_IF, reinterpret_cast<char *>(&idx), sizeof(idx));
    }
#endif
#ifdef Q_OS_LINUX
    if (!m_defaultIfaceName.isEmpty()) {
        setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, m_defaultIfaceName.data(), m_defaultIfaceName.size());
        setsockopt(fd, SOL_SOCKET, SO_MARK, &amnezia::xray::xrayTrafficMark, sizeof(amnezia::xray::xrayTrafficMark));
    }
#endif
}
