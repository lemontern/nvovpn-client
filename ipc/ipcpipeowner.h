#ifndef IPCPIPEOWNER_H
#define IPCPIPEOWNER_H

// NvoVPN. Чей это канал: проверка со стороны приложения (Windows).
//
// Служба создаёт свои каналы так, что посторонняя программа не может добавить к ним свои экземпляры (см.
// ipcpipeguard.h). Но пока службы нет — обновление, сбой, остановка — имя канала свободно, и программа с правами
// обычного пользователя может создать канал с этим именем сама. Приложение подключилось бы к ней и на
// «включить» отдало конфигурацию VPN вместе с ключом клиента.
//
// Отличить такой канал можно по владельцу. Владелец именованного канала — тот, кто создал его первый
// экземпляр: у канала службы это «Система» (или «Администраторы», если службу запустили вручную от
// администратора), у канала, созданного обычной программой, — сам пользователь. Назначить владельцем систему
// или администраторов программа без прав администратора не может. Поэтому приложение пользуется каналом,
// только если его владелец — «Система» или «Администраторы»; иначе подключение закрывается, и по нему ничего не
// передаётся.
//
// Измерено 24.12.2026 на Windows 11 26H2 этими же вызовами: канал службы — владелец S-1-5-18, канал
// администратора — S-1-5-32-544, канал обычной программы — её пользователь; если другая сторона уже закрыла
// подключение, владельца прочитать нельзя (ошибка 233) — такой канал тоже считается чужим.
//
// На macOS и Linux служба не выпускается: там проверка всегда отвечает «свой».

#include <QLocalSocket>
#include <QString>

#ifdef Q_OS_WIN
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
    #include <aclapi.h>
    #include <sddl.h>
#endif

namespace amnezia {

// true — каналом, к которому подключён socket, можно пользоваться. false — нельзя; reason (для журнала) говорит,
// почему. Вызывать сразу после подключения — до первой записи и до того, как приложение начнёт разбирать
// пришедшие по каналу данные.
inline bool ipcPipeOwnerIsTrusted(QLocalSocket *socket, QString *reason = nullptr)
{
#ifdef Q_OS_WIN
    if (!socket) {
        if (reason) {
            *reason = QStringLiteral("there is no connection");
        }
        return false;
    }

    HANDLE pipe = reinterpret_cast<HANDLE>(socket->socketDescriptor());
    if (pipe == nullptr || pipe == INVALID_HANDLE_VALUE) {
        if (reason) {
            *reason = QStringLiteral("the connection has no channel handle");
        }
        return false;
    }

    // Владелец возвращается указателем внутрь descriptor; descriptor освобождается после проверки.
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    const DWORD result = GetSecurityInfo(pipe, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr,
                                         nullptr, &descriptor);
    if (result != ERROR_SUCCESS || owner == nullptr) {
        if (reason) {
            *reason = QStringLiteral("cannot read the channel owner, error %1").arg(result);
        }
        if (descriptor) {
            LocalFree(descriptor);
        }
        return false;
    }

    const bool trusted = IsWellKnownSid(owner, WinLocalSystemSid) || IsWellKnownSid(owner, WinBuiltinAdministratorsSid);
    if (!trusted && reason) {
        QString ownerText = QStringLiteral("unknown");
        LPWSTR text = nullptr;
        if (ConvertSidToStringSidW(owner, &text) && text != nullptr) {
            ownerText = QString::fromWCharArray(text);
            LocalFree(text);
        }
        *reason = QStringLiteral("the channel was created by another program, its owner is %1 "
                                 "(expected the system or the administrators)").arg(ownerText);
    }
    LocalFree(descriptor);
    return trusted;
#else
    Q_UNUSED(socket)
    Q_UNUSED(reason)
    return true;
#endif
}

// Можно ли подключаться к каналу прямо сейчас. false — канал с таким именем есть, но свободных экземпляров у него
// нет. У службы свободные экземпляры есть всегда, значит, это не её канал; к тому же QLocalSocket при
// подключении к такому каналу ждал бы свободного экземпляра до пяти секунд прямо в потоке окна. Если канала нет
// вовсе, ответ true: подключение сразу закончится ошибкой «служба не найдена», как и раньше.
// Измерено 24.12.2026 на Windows 11 26H2: канал службы — ответ за доли миллисекунды; канал с занятым
// единственным экземпляром — отказ с ошибкой 121; канала нет — отказ с ошибкой 2.
// serverName — имя, как его получает QLocalSocket::connectToServer(): короткое либо полное («\\.\pipe\…»).
inline bool ipcPipeAcceptsConnections(const QString &serverName)
{
#ifdef Q_OS_WIN
    const QString prefix = QStringLiteral("\\\\.\\pipe\\");
    const QString fullName = serverName.startsWith(prefix) ? serverName : QString(prefix + serverName);
    if (WaitNamedPipeW(reinterpret_cast<const wchar_t *>(fullName.utf16()), NMPWAIT_NOWAIT)) {
        return true;
    }
    return GetLastError() != ERROR_SEM_TIMEOUT;
#else
    Q_UNUSED(serverName)
    return true;
#endif
}

} // namespace amnezia

#endif // IPCPIPEOWNER_H
