#ifndef XRAYCONFIGGUARD_H
#define XRAYCONFIGGUARD_H

// NvoVPN: конфиг встроенного xray приходит в службу от клиента по IPC, а сам xray работает внутри
// службы. Служба принимает только то, что нужно клиенту NvoVPN: журнал без записи в файлы,
// входящие соединения только на локальном адресе, без ссылок на файлы сертификатов и ключей.
// Клиент собирает конфиг из ссылки vless:// (client/core/utils/serialization/vless.cpp): один
// входящий socks на 127.0.0.1 и один исходящий — такой конфиг проходит без изменений по смыслу.
//
// 29.12.2026: принимается только то, что формирует клиент, и только в точном написании. Ядро xray сопоставляет
// названия разделов и полей иначе, чем сравнение строк: без учёта регистра. Поэтому на верхнем уровне и у
// входящих допустимы только перечисленные ключи, любой другой ключ — отказ. Исходящие не фильтруются (там
// настройки транспорта, которые задаёт сервер), кроме ссылок на файлы.
// Ядру уходит JSON, пересобранный здесь, а не исходный текст: что проверено, то и запускается.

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

// Есть ли на любой глубине ключ, который xray читает как путь к файлу (certificateFile, keyFile, masterKeyLog).
// Названия сравниваются так же, как их сопоставляет ядро: без учёта регистра и с приведением знаков, которые
// Юникод приравнивает к латинским буквам (toCaseFolded, а не toLower).
inline bool hasFileReference(const QJsonValue &value, int depth = 0)
{
    static const QSet<QString> fileKeys { QStringLiteral("certificatefile"), QStringLiteral("keyfile"),
                                          QStringLiteral("masterkeylog") };
    if (depth > 64) {
        return true; // клиент NvoVPN такой вложенности не создаёт
    }
    if (value.isObject()) {
        const QJsonObject object = value.toObject();
        for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
            const QJsonValue item = it.value();
            const bool empty = item.isNull() || item.isUndefined() || (item.isString() && item.toString().isEmpty());
            if (fileKeys.contains(it.key().toCaseFolded()) && !empty) {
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

// Есть ли на любой глубине строковое значение с приставкой «env:». Адрес или порт с такой приставкой ядро заменяет
// значением переменной окружения процесса — здесь это процесс службы. Клиент таких значений не создаёт.
// Сравнение точное, как в ядре.
inline bool hasEnvReference(const QJsonValue &value, int depth = 0)
{
    if (depth > 64) {
        return true; // клиент NvoVPN такой вложенности не создаёт
    }
    if (value.isString()) {
        return value.toString().startsWith(QLatin1String("env:"));
    }
    if (value.isObject()) {
        const QJsonObject object = value.toObject();
        for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
            if (hasEnvReference(it.value(), depth + 1)) {
                return true;
            }
        }
    } else if (value.isArray()) {
        const QJsonArray array = value.toArray();
        for (const QJsonValue &item : array) {
            if (hasEnvReference(item, depth + 1)) {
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

    // Разделы верхнего уровня: только те, что формирует клиент, в точном написании. Всё прочее, что знает ядро
    // (routing, dns, policy, api, metrics, stats, reverse, fakeDns, observatory, burstObservatory, transport,
    // version), клиенту не нужно, а часть из этого даёт управление ядром на ходу или новые входящие.
    static const QSet<QString> rootKeys { QStringLiteral("log"), QStringLiteral("inbounds"), QStringLiteral("outbounds") };
    for (auto it = root.constBegin(); it != root.constEnd(); ++it) {
        if (!rootKeys.contains(it.key())) {
            return reject("config has a section the client does not use");
        }
    }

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

    // Входящие: только socks (к нему подключается tun2socks) и только на локальном адресе; если адрес не указан,
    // ставим локальный. Ключи — только те, что пишет клиент: поле в другом написании прошло бы мимо проверок
    // ниже, а настройки транспорта входящему клиента не нужны вовсе.
    if (root.contains(QStringLiteral("inbounds"))) {
        if (!root.value(QStringLiteral("inbounds")).isArray()) {
            return reject("inbounds is not an array");
        }
        static const QSet<QString> inboundKeys { QStringLiteral("listen"),   QStringLiteral("port"), QStringLiteral("protocol"),
                                                 QStringLiteral("settings"), QStringLiteral("tag"),  QStringLiteral("sniffing") };
        QJsonArray inbounds = root.value(QStringLiteral("inbounds")).toArray();
        for (int i = 0; i < inbounds.size(); ++i) {
            if (!inbounds.at(i).isObject()) {
                return reject("inbound is not an object");
            }
            QJsonObject inbound = inbounds.at(i).toObject();
            for (auto it = inbound.constBegin(); it != inbound.constEnd(); ++it) {
                if (!inboundKeys.contains(it.key())) {
                    return reject("inbound has a field the client does not use");
                }
            }
            if (inbound.value(QStringLiteral("protocol")).toString() != QLatin1String("socks")) {
                return reject("inbound is not socks");
            }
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

    // Исходящие: массив объектов. Содержимое задаёт сервер (в том числе настройки транспорта), оно не фильтруется.
    if (root.contains(QStringLiteral("outbounds"))) {
        if (!root.value(QStringLiteral("outbounds")).isArray()) {
            return reject("outbounds is not an array");
        }
        const QJsonArray outbounds = root.value(QStringLiteral("outbounds")).toArray();
        for (const QJsonValue &outbound : outbounds) {
            if (!outbound.isObject()) {
                return reject("outbound is not an object");
            }
        }
    }

    if (xrayguard::hasFileReference(root)) {
        return reject("config refers to a file");
    }
    if (xrayguard::hasEnvReference(root)) {
        return reject("config refers to the environment");
    }

    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

} // namespace amnezia

#endif // XRAYCONFIGGUARD_H
