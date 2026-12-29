#include "ipcserverprocess.h"
#include "ipc.h"
#include <QProcess>

#ifndef Q_OS_IOS

IpcServerProcess::IpcServerProcess(QObject *parent) :
    IpcProcessInterfaceSource(parent),
    m_process(QSharedPointer<QProcess>(new QProcess()))
{
    connect(m_process.data(), &QProcess::errorOccurred, this, &IpcServerProcess::errorOccurred);
    connect(m_process.data(), QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this, &IpcServerProcess::finished);
    connect(m_process.data(), &QProcess::readyRead, this, &IpcServerProcess::readyRead);
    connect(m_process.data(), &QProcess::readyReadStandardError, this, &IpcServerProcess::readyReadStandardError);
    connect(m_process.data(), &QProcess::readyReadStandardOutput, this, &IpcServerProcess::readyReadStandardOutput);
    connect(m_process.data(), &QProcess::started, this, &IpcServerProcess::started);
    connect(m_process.data(), &QProcess::stateChanged, this, &IpcServerProcess::stateChanged);

    connect(m_process.data(), &QProcess::errorOccurred, [&](QProcess::ProcessError error){
        qDebug() << "IpcServerProcess errorOccurred " << error;
    });

}

IpcServerProcess::~IpcServerProcess()
{
    qDebug() << "IpcServerProcess::~IpcServerProcess";
}

void IpcServerProcess::start()
{
    if (m_process->program().isEmpty()) {
        // NvoVPN 29.12.2026: запускать нечего — программа не задана или служба её не выдаёт (см. permittedProcessPath
        // в ipc.h). Раньше выполнение шло дальше: завершение процессов по имени получало пустое имя (на Linux это
        // pkill с пустым шаблоном, а под него подходит любой процесс), и QProcess запускался без программы.
        // Приложению сообщаем то же, что оно получало от QProcess и раньше: запуск не удался.
        qDebug() << "IpcServerProcess failed to start, program is empty";
        emit errorOccurred(QProcess::FailedToStart);
        return;
    }

    Utils::killProcessByName(m_process->program());
#ifdef Q_OS_WIN
    // NvoVPN: процесс этой же программы, оставшийся от прежнего запуска службы, держит сетевой адаптер и не даёт
    // подняться новому. Вызов выше на Windows его не находит: он сравнивает полный путь с именем образа.
    Utils::killOwnStaleProcesses(m_process->program());
#endif
    m_process->start();
    qDebug() << "IpcServerProcess started, " << m_process->program() << m_process->arguments();

    m_process->waitForStarted();
}

void IpcServerProcess::terminate() {
    m_process->terminate();
}

void IpcServerProcess::kill() {
    m_process->kill();
}

void IpcServerProcess::close()
{
    m_process->close();
}

void IpcServerProcess::stopAbandoned()
{
    if (m_process->state() == QProcess::NotRunning) {
        return;
    }
    qInfo() << "IpcServerProcess: stopping the process left by the application:" << m_process->program();
    m_process->kill();
    // Ждём выхода: процесс держит сетевой адаптер, новому подключению он нужен свободным.
    m_process->waitForFinished(3000);
}

void IpcServerProcess::setArguments(const QStringList &arguments)
{
    m_process->setArguments(amnezia::sanitizeArguments(m_program, arguments));
}

void IpcServerProcess::setInputChannelMode(QProcess::InputChannelMode mode)
{
     m_process->setInputChannelMode(mode);
}

void IpcServerProcess::setNativeArguments(const QString &arguments)
{
    // NvoVPN: аргументы принимаются только через setArguments(); клиент этот вызов не использует.
    Q_UNUSED(arguments)
}

void IpcServerProcess::setProcessChannelMode(QProcess::ProcessChannelMode mode)
{
    m_process->setProcessChannelMode(mode);
}

void IpcServerProcess::setProgram(int programId)
{
    // NvoVPN: Q_ASSERT в выпускной сборке не действует, поэтому границы проверяются явно.
    const bool known = programId > static_cast<int>(amnezia::PermittedProcess::Invalid)
            && programId < static_cast<int>(amnezia::PermittedProcess::PermittedProcessCount);
    m_program = known ? static_cast<amnezia::PermittedProcess>(programId) : amnezia::PermittedProcess::Invalid;
    m_process->setProgram(amnezia::permittedProcessPath(m_program));
    m_process->setArguments({});
}

void IpcServerProcess::setWorkingDirectory(const QString &dir)
{
    // NvoVPN: рабочий каталог процесса клиент не задаёт.
    Q_UNUSED(dir)
}

QByteArray IpcServerProcess::readAll()
{
    return m_process->readAll();
}

QByteArray IpcServerProcess::readAllStandardError()
{
    return m_process->readAllStandardError();
}

QByteArray IpcServerProcess::readAllStandardOutput()
{
    return m_process->readAllStandardOutput();
}

bool IpcServerProcess::waitForStarted() {
    return m_process->waitForStarted();
}

bool IpcServerProcess::waitForStarted(int msecs) {
    return m_process->waitForStarted(msecs);
}

bool IpcServerProcess::waitForFinished() {
    return m_process->waitForFinished();
}

bool IpcServerProcess::waitForFinished(int msecs) {
    return m_process->waitForFinished(msecs);
}

#endif
