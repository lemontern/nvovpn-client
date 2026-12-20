#ifndef XRAYADDRESSPIN_H
#define XRAYADDRESSPIN_H

#include <QHostAddress>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>

// Подстановка адреса сервера в конфиг xray до подъёма туннеля (21.12.2026).
//
// Когда адрес подключения в конфиге — имя (путь через CDN или вход с доменным именем), ядро xray разрешает
// его само в момент первого соединения. К этому моменту туннель уже поднят: запрос к DNS идёт в туннель,
// а туннель не может установиться, пока имя не разрешено. Выручает только DNS в локальной сети (роутер);
// при DNS вне локальной сети (публичный, адреса оператора при PPPoE или модеме) подключение не
// устанавливается вовсе: ни одного пакета к серверу. На Android имя разрешается заранее и в конфиг
// подставляется адрес (Xray.kt) — здесь то же для остальных платформ: приложение уже разрешило имя сервера
// до подъёма туннеля (XrayProtocol::m_remoteAddress).
//
// Имя для TLS (SNI) и заголовок Host остаются именем: по ним CDN и входы находят нужный сервер. Если они
// в конфиге не заданы явно, ядро брало бы их из адреса подключения, поэтому здесь они проставляются именем.
namespace amnezia::xraypin
{

inline bool isIpLiteral(const QString &value)
{
    QHostAddress address;
    return address.setAddress(value);
}

// Меняет в исходящих подключениях адрес host на ip. Возвращает число изменённых адресов.
// Ничего не делает, если host уже адрес, либо ip — не IPv4-адрес.
inline int pinOutboundAddress(QJsonObject &config, const QString &host, const QString &ip)
{
    if (host.isEmpty() || isIpLiteral(host)) {
        return 0;
    }
    QHostAddress resolved;
    if (!resolved.setAddress(ip) || resolved.protocol() != QAbstractSocket::IPv4Protocol) {
        return 0;
    }

    int changed = 0;
    QJsonArray outbounds = config.value(QStringLiteral("outbounds")).toArray();
    for (int i = 0; i < outbounds.size(); ++i) {
        QJsonObject outbound = outbounds.at(i).toObject();
        QJsonObject settings = outbound.value(QStringLiteral("settings")).toObject();
        bool pinned = false;

        // vless, vmess: settings.vnext[].address; trojan, shadowsocks: settings.servers[].address
        for (const QString &listKey : { QStringLiteral("vnext"), QStringLiteral("servers") }) {
            QJsonArray servers = settings.value(listKey).toArray();
            bool listChanged = false;
            for (int j = 0; j < servers.size(); ++j) {
                QJsonObject server = servers.at(j).toObject();
                if (server.value(QStringLiteral("address")).toString().compare(host, Qt::CaseInsensitive) == 0) {
                    server.insert(QStringLiteral("address"), ip);
                    servers.replace(j, server);
                    listChanged = true;
                    ++changed;
                }
            }
            if (listChanged) {
                settings.insert(listKey, servers);
                pinned = true;
            }
        }
        if (!pinned) {
            continue;
        }
        outbound.insert(QStringLiteral("settings"), settings);

        // имя сервера для TLS и Host — прежние
        QJsonObject stream = outbound.value(QStringLiteral("streamSettings")).toObject();
        const QString security = stream.value(QStringLiteral("security")).toString();
        const QString tlsKey = security == QLatin1String("tls") ? QStringLiteral("tlsSettings")
                : security == QLatin1String("xtls") ? QStringLiteral("xtlsSettings")
                : security == QLatin1String("reality") ? QStringLiteral("realitySettings") : QString();
        if (!tlsKey.isEmpty()) {
            QJsonObject tls = stream.value(tlsKey).toObject();
            if (tls.value(QStringLiteral("serverName")).toString().isEmpty()) {
                tls.insert(QStringLiteral("serverName"), host);
                stream.insert(tlsKey, tls);
            }
        }
        const QString network = stream.value(QStringLiteral("network")).toString();
        if (network == QLatin1String("ws")) {
            QJsonObject ws = stream.value(QStringLiteral("wsSettings")).toObject();
            QJsonObject headers = ws.value(QStringLiteral("headers")).toObject();
            if (headers.value(QStringLiteral("Host")).toString().isEmpty() && ws.value(QStringLiteral("host")).toString().isEmpty()) {
                headers.insert(QStringLiteral("Host"), host);
                ws.insert(QStringLiteral("headers"), headers);
                stream.insert(QStringLiteral("wsSettings"), ws);
            }
        } else if (network == QLatin1String("xhttp") || network == QLatin1String("splithttp")
                   || network == QLatin1String("httpupgrade")) {
            const QString key = network == QLatin1String("httpupgrade") ? QStringLiteral("httpupgradeSettings")
                    : network == QLatin1String("xhttp") ? QStringLiteral("xhttpSettings") : QStringLiteral("splithttpSettings");
            QJsonObject transport = stream.value(key).toObject();
            if (transport.value(QStringLiteral("host")).toString().isEmpty()) {
                transport.insert(QStringLiteral("host"), host);
                stream.insert(key, transport);
            }
        } else if (network == QLatin1String("grpc")) {
            QJsonObject grpc = stream.value(QStringLiteral("grpcSettings")).toObject();
            if (grpc.value(QStringLiteral("authority")).toString().isEmpty()) {
                grpc.insert(QStringLiteral("authority"), host);
                stream.insert(QStringLiteral("grpcSettings"), grpc);
            }
        } else if (network == QLatin1String("http") || network == QLatin1String("h2")) {
            QJsonObject http = stream.value(QStringLiteral("httpSettings")).toObject();
            if (http.value(QStringLiteral("host")).toArray().isEmpty()) {
                http.insert(QStringLiteral("host"), QJsonArray { host });
                stream.insert(QStringLiteral("httpSettings"), http);
            }
        }
        if (!stream.isEmpty()) {
            outbound.insert(QStringLiteral("streamSettings"), stream);
        }
        outbounds.replace(i, outbound);
    }

    if (changed > 0) {
        config.insert(QStringLiteral("outbounds"), outbounds);
    }
    return changed;
}

} // namespace amnezia::xraypin

#endif // XRAYADDRESSPIN_H
