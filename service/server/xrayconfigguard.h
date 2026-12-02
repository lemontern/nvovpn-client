#ifndef XRAYCONFIGGUARD_H
#define XRAYCONFIGGUARD_H

// NvoVPN: конфиг встроенного xray приходит в службу от клиента по IPC, а сам xray работает внутри
// службы. Служба принимает только то, что нужно клиенту NvoVPN: журнал без записи в файлы,
// входящие соединения только на локальном адресе, без ссылок на файлы сертификатов и ключей.
// Клиент собирает конфиг из ссылки vless:// (client/core/utils/serialization/vless.cpp): один
// входящий socks на 127.0.0.1 и один исходящий — такой конфиг проходит без изменений по смыслу.

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QSet>
#include <QString>

namespace amnezia {

namespace xrayguard {

inline bool isLocalListenAddress(const QString &listen)
{
    const QString v = listen.trimmed().toLower();
    return v == QLatin1String("127.0.0.1") || v == QLatin1String("::1") || v == QLatin1String("[::1]")
            || v == QLatin1String("localhost");
}

// Есть ли на любой глубине ключ, который xray читает как путь к файлу.
inline bool hasFileReference(const QJsonValue &value, int depth = 0)
{
    static const QSet<QString> fileKeys { QStringLiteral("certificateFile"), QStringLiteral("keyFile"),
                                          QStringLiteral("masterKeyLog") };
    if (depth > 64) {
        return true; // клиент NvoVPN такой вложенности не создаёт
    }
    if (value.isObject()) {
        const QJsonObject object = value.toObject();
        for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
            const QJsonValue item = it.value();
            const bool empty = item.isNull() || item.isUndefined() || (item.isString() && item.toString().isEmpty());
            if (fileKeys.contains(it.key()) && !empty) {
                return true;
            }
            if (hasFileReference(item, depth + 1)) {
                return true;
            }
        }
    } else if (value.isArray()) {
        const QJsonArray array = value.toArray();
        for (const QJsonValue &item : array) {
            if (hasFileReference(item, depth + 1)) {
                return true;
            }
        }
    }
    return false;
}

// Адрес сервера из первого исходящего подключения: settings.vnext[0].address, settings.servers[0].address
// или settings.address. Пусто, если такого подключения в конфиге нет.
inline QString firstOutboundAddress(const QByteArray &configJson)
{
    const QJsonArray outbounds = QJsonDocument::fromJson(configJson).object().value(QStringLiteral("outbounds")).toArray();
    for (const QJsonValue &item : outbounds) {
        const QJsonObject settings = item.toObject().value(QStringLiteral("settings")).toObject();
        for (const char *list : { "vnext", "servers" }) {
            const QString address = settings.value(QLatin1String(list)).toArray().at(0).toObject().value(QStringLiteral("address")).toString();
            if (!address.isEmpty()) {
                return address;
            }
        }
        const QString address = settings.value(QStringLiteral("address")).toString();
        if (!address.isEmpty()) {
            return address;
        }
    }
    return QString();
}

} // namespace xrayguard

// Возвращает конфиг, который служба отдаёт xray. Пустой результат — конфиг не принят, причина в reason.
inline QByteArray guardedXrayConfig(const QString &config, QString *reason = nullptr)
{
    const auto reject = [reason](const char *why) {
        if (reason) {
            *reason = QString::fromLatin1(why);
        }
        return QByteArray();
    };

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(config.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        return reject("config is not a JSON object");
    }
    QJsonObject root = document.object();

    // Журнал: остаётся только уровень. Вывод xray служба и так получает через свой обработчик журнала.
    if (root.contains(QStringLiteral("log"))) {
        static const QSet<QString> levels { QStringLiteral("debug"), QStringLiteral("info"), QStringLiteral("warning"),
                                            QStringLiteral("error"), QStringLiteral("none") };
        const QString level = root.value(QStringLiteral("log")).toObject().value(QStringLiteral("loglevel")).toString().toLower();
        QJsonObject log;
        if (levels.contains(level)) {
            log.insert(QStringLiteral("loglevel"), level);
        }
        root.insert(QStringLiteral("log"), log);
    }

    // Входящие: только на локальном адресе; если адрес не указан, ставим 127.0.0.1.
    if (root.contains(QStringLiteral("inbounds"))) {
        if (!root.value(QStringLiteral("inbounds")).isArray()) {
            return reject("inbounds is not an array");
        }
        QJsonArray inbounds = root.value(QStringLiteral("inbounds")).toArray();
        for (int i = 0; i < inbounds.size(); ++i) {
            if (!inbounds.at(i).isObject()) {
                return reject("inbound is not an object");
            }
            QJsonObject inbound = inbounds.at(i).toObject();
            const QJsonValue listen = inbound.value(QStringLiteral("listen"));
            const bool missing = listen.isUndefined() || listen.isNull() || (listen.isString() && listen.toString().isEmpty());
            if (missing) {
                inbound.insert(QStringLiteral("listen"), QStringLiteral("127.0.0.1"));
                inbounds[i] = inbound;
            } else if (!listen.isString() || !xrayguard::isLocalListenAddress(listen.toString())) {
                return reject("inbound listens on a non-local address");
            }
        }
        root.insert(QStringLiteral("inbounds"), inbounds);
    }

    if (xrayguard::hasFileReference(root)) {
        return reject("config refers to a file");
    }

    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

} // namespace amnezia

#endif // XRAYCONFIGGUARD_H
