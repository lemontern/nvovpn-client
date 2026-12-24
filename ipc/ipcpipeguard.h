#ifndef IPCPIPEGUARD_H
#define IPCPIPEGUARD_H

// NvoVPN. Права на именованные каналы службы (Windows).
//
// QLocalServer с WorldAccessOption создаёт канал с полным доступом для всех: иначе к службе, работающей от
// системы, не подключится приложение обычного пользователя. Но полный доступ — это ещё и право создавать
// собственные экземпляры того же канала и менять его права. Экземпляры одного имени Windows раздаёт
// подключающимся в порядке их создания, поэтому любая программа на компьютере могла добавить к каналу службы
// свои экземпляры и получать подключения приложения — вместе с конфигурацией VPN и ключом клиента. Так вели
// себя две службы с одним именем канала (см. ipc.h); своё имя от этого не защищает.
//
// Права именованного канала задаёт тот, кто создал его ПЕРВЫЙ экземпляр: у следующих экземпляров переданные
// права не действуют. Поэтому перед QLocalServer::listen() служба создаёт первый экземпляр сама:
//   * системе и администраторам — всё; остальным — подключаться, читать и писать, но не создавать экземпляры
//     и не менять права и владельца канала;
//   * с требованием «только первый экземпляр»: если имя уже занято, канал не открывается вовсе — иначе служба
//     молча присоединилась бы к чужому каналу с чужими правами;
//   * экземпляр сразу переводится в состояние «отключён» (DisconnectNamedPipe): подключиться к нему нельзя,
//     и приложение попадает на экземпляры QLocalServer, а не на этот.
// После listen() этот экземпляр закрывается: права канала держатся, пока жив хотя бы один его экземпляр.
//
// Поведение Windows, на которое это опирается, измерено 24.12.2026 на Windows 11 26H2: обычная программа
// подключается к такому каналу для чтения и записи, но создать свой экземпляр не может (ошибка 5); экземпляр,
// созданный следом так, как это делает Qt, прав канала не меняет; «отключённый» экземпляр подключений не
// получает; на занятом имени создание с требованием «только первый» завершается ошибкой 5 (если число
// экземпляров чужого канала ограничено и исчерпано — ошибкой 231).
//
// На macOS и Linux служба не выпускается: там reserve() ничего не делает и возвращает true.

#include <QString>

#ifdef Q_OS_WIN
    #include <QDebug>
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
    #include <sddl.h>
#endif

namespace amnezia {

// Права канала на языке описания прав Windows (SDDL): система (SY) и администраторы (BA) — полный доступ;
// все остальные (WD) — 0x12019b: чтение и запись данных и атрибутов, чтение прав, ожидание. Права «создавать
// экземпляры канала» (0x4), менять права и владельца и удалять в этом наборе нет.
inline constexpr wchar_t ipcPipeSddl[] = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;0x12019b;;;WD)";

// Полное имя канала из имени, которое получает QLocalServer::listen(): правило то же, что в Qt
// (qlocalserver_win.cpp, QLocalServerPrivate::listen).
inline QString ipcPipeFullName(const QString &serverName)
{
    const QString prefix = QStringLiteral("\\\\.\\pipe\\");
    if (serverName.startsWith(prefix)) {
        return serverName;
    }
    return prefix + serverName;
}

class IpcPipeGuard
{
public:
    IpcPipeGuard() = default;
    ~IpcPipeGuard() { release(); }
    IpcPipeGuard(const IpcPipeGuard &) = delete;
    IpcPipeGuard &operator=(const IpcPipeGuard &) = delete;

    // Создать первый экземпляр канала с правами службы. serverName — то же имя, что затем получит
    // QLocalServer::listen(). false — канал открывать нельзя; причина (для журнала) — в error.
    bool reserve(const QString &serverName, QString *error = nullptr)
    {
        release();
        m_nameInUse = false;
#ifdef Q_OS_WIN
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(ipcPipeSddl, SDDL_REVISION_1, &descriptor, nullptr)) {
            if (error) {
                *error = QStringLiteral("cannot build the channel access rights, error %1").arg(GetLastError());
            }
            return false;
        }

        SECURITY_ATTRIBUTES attributes;
        attributes.nLength = sizeof(attributes);
        attributes.lpSecurityDescriptor = descriptor;
        attributes.bInheritHandle = FALSE;

        // Вид канала — тот же, с каким экземпляры создаёт QLocalServer (Qt 6.10.1, qlocalserver_win.cpp,
        // addListener): двусторонний, байтовый, число экземпляров не ограничено, время ожидания 3000 мс. Иначе
        // QLocalServer не добавил бы к этому каналу свои экземпляры.
        const QString fullName = ipcPipeFullName(serverName);
        m_pipe = CreateNamedPipeW(reinterpret_cast<const wchar_t *>(fullName.utf16()),
                                  PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                  PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                  PIPE_UNLIMITED_INSTANCES, 0, 0, 3000, &attributes);
        const DWORD createError = GetLastError();
        LocalFree(descriptor);

        if (m_pipe == INVALID_HANDLE_VALUE) {
            // Имя занято: ошибка 5 — у канала с этим именем уже есть экземпляры; ошибка 231 — то же, но число
            // экземпляров у него ограничено и исчерпано.
            m_nameInUse = createError == ERROR_ACCESS_DENIED || createError == ERROR_PIPE_BUSY;
            if (error) {
                *error = (m_nameInUse ? QStringLiteral("the channel name is already in use (error %1)")
                                      : QStringLiteral("cannot create the first channel instance, error %1"))
                                 .arg(createError);
            }
            return false;
        }

        // К этому экземпляру подключаться не должны: он только задаёт права канала.
        if (!DisconnectNamedPipe(m_pipe)) {
            qWarning() << "IPC: cannot park the first channel instance, error" << GetLastError()
                       << "- one connection may be dropped while the channel is being opened";
        }
        return true;
#else
        Q_UNUSED(serverName)
        Q_UNUSED(error)
        return true;
#endif
    }

    // После неудачного reserve(): true — канал с этим именем уже создан кем-то другим.
    bool nameInUse() const { return m_nameInUse; }

    // Закрыть свой экземпляр. Вызывать после QLocalServer::listen(); безвредно, если экземпляра нет.
    void release()
    {
#ifdef Q_OS_WIN
        if (m_pipe != INVALID_HANDLE_VALUE) {
            CloseHandle(m_pipe);
            m_pipe = INVALID_HANDLE_VALUE;
        }
#endif
    }

private:
    bool m_nameInUse = false;
#ifdef Q_OS_WIN
    HANDLE m_pipe = INVALID_HANDLE_VALUE;
#endif
};

} // namespace amnezia

#endif // IPCPIPEGUARD_H
