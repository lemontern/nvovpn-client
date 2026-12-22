#ifndef NETWORKUTILITIES_H
#define NETWORKUTILITIES_H

#include <QRegularExpression>
#include <QRegExp>
#include <QString>
#include <QHostAddress>
#include <QNetworkReply>
#include <QtNetwork/qnetworkinterface.h>

class NetworkUtilities : public QObject
{
    Q_OBJECT
public:
    static QString getIPAddress(const QString &host);
    static QString getStringBetween(const QString &s, const QString &a, const QString &b);
    static bool checkIPv4Format(const QString &ip);
    static bool checkIpSubnetFormat(const QString &ip);
    static bool checkIpv6Enabled();
    // NvoVPN: routeTarget — адрес сервера; на Windows адаптер выбирается по маршруту до него (см. uplinkIndexTo).
    static QPair<QString, QNetworkInterface> getGatewayAndIface(const QHostAddress &routeTarget = QHostAddress());
    // Returns the Interface Index that could Route to dst
    static int AdapterIndexTo(const QHostAddress& dst);
    // NvoVPN: индекс интерфейса, через который система сейчас ходит до dst; -1, если подходящего маршрута нет.
    static int uplinkIndexTo(const QHostAddress &dst);
#if defined(Q_OS_WIN) && defined(AMNEZIA_DESKTOP)
    // NvoVPN (22.12.2026): есть ли у устройства поднятый адаптер со шлюзом, кроме туннеля (туннель узнаётся по части
    // имени адаптера и по адресу, если он известен). Виртуальные адаптеры гипервизоров подняты всегда и адрес имеют,
    // но шлюза у них нет — «сетью» они не считаются. Не удалось спросить систему — false.
    static bool hasGatewayOutsideTunnel(const QString &tunnelName, const QHostAddress &tunnelAddress);
#endif

    static QRegularExpression ipAddressRegExp();
    static QRegExp ipAddressWithSubnetRegExp();
    static QRegExp ipNetwork24RegExp();
    static QRegExp ipPortRegExp();
    static QRegExp domainRegExp();

    static QString netMaskFromIpWithSubnet(const QString ip);
    static QString ipAddressFromIpWithSubnet(const QString ip);
    static QStringList summarizeRoutes(const QStringList &ips, const QString cidr);
};

#endif // NETWORKUTILITIES_H
