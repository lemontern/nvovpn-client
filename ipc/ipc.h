#ifndef IPC_H
#define IPC_H

#include <QObject>
#include <QString>
#include <QRegularExpression>
#include <QSet>

#include "../client/core/utils/utilities.h"

// NvoVPN: имя канала между окном и службой — своё. Прежнее имя досталось от AmneziaVPN и совпадало с каналом его
// службы. На компьютере, где установлены обе программы, обе службы слушали одно имя, и система отдавала подключение
// окна любой из них: окно NvoVPN могло попасть в чужую службу и на каждое подключение получать ошибку
// вспомогательной службы (603) — до перезапуска окна. От этого же имени образуются каналы процессов (…_<номер>).
#define IPC_SERVICE_URL "local:NvoVpnIpcInterface"

namespace amnezia {

// NvoVPN: что служба отвечает приложению на createPrivilegedProcess(), когда процесс создать не удалось. Номера
// процессов положительные.
constexpr int ipcProcessChannelFailed = -1;        // канал процесса открыть не удалось
constexpr int ipcProcessChannelNameTaken = -2;     // имя канала процесса занято другой программой (ipcpipeguard.h)

enum PermittedProcess {
    Invalid,
    OpenVPN,
    Wireguard,
    Tun2Socks,
    CertUtil,
    PermittedProcessCount
};

inline QString permittedProcessPath(PermittedProcess pid)
{
    // NvoVPN: служба запускает только tun2socks. OpenVPN, IKEv2 (certutil) и внешний WireGuard
    // в NvoVPN не используются, поэтому путей к ним служба не выдаёт.
    if (pid != PermittedProcess::Tun2Socks) {
        return "";
    }

    switch (pid) {
        case PermittedProcess::OpenVPN:
            return Utils::openVpnExecPath();
        case PermittedProcess::Wireguard:
            return Utils::wireguardExecPath();
        case PermittedProcess::CertUtil:
            return Utils::certUtilPath();
        case PermittedProcess::Tun2Socks:
            return Utils::tun2socksPath();
        default:
            return "";
    }
}


inline QString getIpcServiceUrl() {
#ifdef Q_OS_WIN
    return IPC_SERVICE_URL;
#else
    return QString("/tmp/%1").arg(IPC_SERVICE_URL);
#endif
}

inline QString getIpcProcessUrl(int pid) {
#ifdef Q_OS_WIN
    return QString("%1_%2").arg(IPC_SERVICE_URL).arg(pid);
#else
    return QString("/tmp/%1_%2").arg(IPC_SERVICE_URL).arg(pid);
#endif
}

inline QStringList sanitizeArguments(PermittedProcess proc, const QStringList &args) {
    using Validator = std::function<bool(const QString&)>;
    QMap<QString, Validator> namedArgs;
    QList<Validator> positionalArgs;

    // NvoVPN: аргументы принимаются только для tun2socks, см. permittedProcessPath().
    if (proc != Tun2Socks) {
        return {};
    }

    switch (proc) {
    case OpenVPN: {
        namedArgs["--config"] = [](const QString& v) { return !v.isEmpty(); };
        namedArgs["--management"] = [](const QString& v) { return !v.isEmpty(); };
        namedArgs["--management-client"] = nullptr;
        positionalArgs.append([](const QString& v) {
            bool ok;
            int port = v.toInt(&ok);
            return ok && port > 0 && port <= 65535;
        });
        break;
    }
    case Tun2Socks:
        namedArgs["-device"] = [](const QString& v) { return v.startsWith("tun://"); };
        namedArgs["-proxy"] = [](const QString& v) { return v.startsWith("socks5://"); };
        break;
    case CertUtil:
        return args;
    default:
        return {};
    }

    QStringList sanitized;

    for (int i = 0, pos = 0; i < args.size(); i++) {
        const auto& key = args[i];

        if (const auto found = namedArgs.find(key); found != namedArgs.end()) {
            const auto validator = found.value();

            if (validator) {
                if (i + 1 < args.size()) {
                    const auto& value = args[i+1];
                    if (validator(value)) {
                        sanitized << key << value;
                        i++;
                    }
                }
            } else {
                sanitized << key;
            }
        } else if (pos < positionalArgs.size()) {
            if (const auto validator = positionalArgs[pos]; validator && validator(key)) {
                sanitized << key;
                pos++;
            }
        }
    }

    return sanitized;
}

} // namespace amnezia

#endif // IPC_H
