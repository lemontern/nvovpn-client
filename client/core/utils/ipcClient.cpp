#include "ipcClient.h"
#include "ipc.h"
#include "ipcTrustedTransport.h"
#include <QRemoteObjectNode>
#include <QtNetwork/qlocalsocket.h>

IpcClient::IpcClient(QObject *parent) : QObject(parent)
{
    // NvoVPN: на Windows адрес ведёт на подключение с проверкой владельца канала (ipcTrustedTransport.h).
    m_node.connectToNode(amnezia::ipcClientUrl(amnezia::getIpcServiceUrl()));
    m_interface.reset(m_node.acquire<IpcInterfaceReplica>());
}

amnezia::ErrorCode IpcClient::serviceFailureCode()
{
    // Чужой канал замечает либо приложение (подключение стоит в отказе), либо служба (имя канала процесса занято).
    const bool processChannelTaken = amnezia::ipcTakeProcessChannelTaken();
    return (processChannelTaken || amnezia::ipcForeignChannelSeen()) ? amnezia::ErrorCode::AmneziaServiceChannelForeign
                                                                     : amnezia::ErrorCode::AmneziaServiceConnectionFailed;
}

IpcClient& IpcClient::Instance()
{
    thread_local IpcClient ipcClient;
    return ipcClient;
}

QSharedPointer<IpcInterfaceReplica> IpcClient::Interface()
{
    QSharedPointer<IpcInterfaceReplica> rep = Instance().m_interface;
    if (rep.isNull()) {
        qCritical() << "IpcClient::Interface(): Failed to acquire replica";
        return nullptr;
    }
    if (!rep->waitForSource(1000)) {
        qCritical() << "IpcClient::Interface(): Failed to initialize replica";
        return nullptr;
    }
    if (!rep->isReplicaValid()) {
        qWarning() << "IpcClient::Interface(): Replica is invalid";
    }
    return rep;
}

QSharedPointer<IpcProcessInterfaceReplica> IpcClient::CreatePrivilegedProcess()
{
    return withInterface([](QSharedPointer<IpcInterfaceReplica> &iface) -> QSharedPointer<IpcProcessInterfaceReplica> {
        amnezia::ipcNoteProcessChannelTaken(false);     // отметка прошлой попытки к этой не относится
        auto createPrivilegedProcess = iface->createPrivilegedProcess();
        if (!createPrivilegedProcess.waitForFinished()) {
            qCritical() << "Failed to create privileged process";
            return nullptr;
        }

        const int pid = createPrivilegedProcess.returnValue();
        // NvoVPN: служба не смогла открыть канал процесса (например, его имя занято другой программой) и вернула
        // отрицательный номер. Раньше приложение всё равно подключалось к каналу с таким «номером» и ждало ответа
        // полминуты.
        if (pid < 0) {
            amnezia::ipcNoteProcessChannelTaken(pid == amnezia::ipcProcessChannelNameTaken);
            qCritical() << "IpcClient::CreatePrivilegedProcess(): the service could not open the process channel, answer" << pid;
            return nullptr;
        }

        auto* node = new QRemoteObjectNode();
        node->connectToNode(amnezia::ipcProcessChannelUrl(amnezia::getIpcProcessUrl(pid)));

        QSharedPointer<IpcProcessInterfaceReplica> rep(
            node->acquire<IpcProcessInterfaceReplica>(),
            [node] (IpcProcessInterfaceReplica *ptr) {
                delete ptr;
                node->deleteLater();
            }
        );
        if (rep.isNull()) {
            qCritical() << "IpcClient::CreatePrivilegedProcess(): Failed to acquire replica";
            return nullptr;
        }
        if (!rep->waitForSource()) {
            qCritical() << "IpcClient::CreatePrivilegedProcess(): Failed to initialize replica";
            return nullptr;
        }
        if (!rep->isReplicaValid()) {
            qCritical() << "IpcClient::CreatePrivilegedProcess(): Replica is invalid";
            return nullptr;
        }

        return rep;
    },
    []() -> QSharedPointer<IpcProcessInterfaceReplica> {
        return nullptr;
    });
}
