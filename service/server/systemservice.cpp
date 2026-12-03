#include "version.h"
#include "localserver.h"
#include "systemservice.h"


#ifdef Q_OS_WIN
#include "platforms/windows/daemon/windowsdaemontunnel.h"

namespace {
int s_argc = 0;
char** s_argv = nullptr;
}  // namespace
#endif

SystemService::SystemService(int argc, char **argv)
    : QtService<QCoreApplication>(argc, argv, SERVICE_NAME)
{
    setServiceDescription("Service for AmneziaVPN");

#ifdef Q_OS_WIN
    if(argc > 2){
        s_argc = argc;
        s_argv = argv;
        QStringList tokens;

        for (int i = 1; i < argc; ++i) {
            tokens.append(QString(argv[i]));
        }

        if (!tokens.empty() && tokens[0] == "tunneldaemon") {
            WindowsDaemonTunnel *daemon = new WindowsDaemonTunnel();
            daemon->run(tokens);
        }

    }
#endif

}

void SystemService::start()
{
    QCoreApplication* app = application();
    m_localServer  = new LocalServer();
}

void SystemService::stop()
{
    // NvoVPN: здесь ничего не снимается и объект сервера не удаляется. Этот метод вызывается из обработчика
    // остановки, который ещё не вернул управление диспетчеру служб Windows, а диспетчер обрабатывает команды по
    // одной: остановить отсюда службу туннеля AmneziaWG нельзя, вызов ControlService ждёт 30 секунд и завершается
    // ошибкой. То же верно для сигнала aboutToQuit: начиная с Qt 6.5 он испускается прямо внутри quit(), который
    // вызывается сразу за этим методом (qtservice_win.cpp). Снятие и удаление — в executeApplication().
}

int SystemService::executeApplication()
{
    const int result = QtService<QCoreApplication>::executeApplication();

    // NvoVPN: цикл событий завершён, обработчик остановки уже вернул управление диспетчеру служб; состояние
    // «остановлена» служба сообщит после возврата отсюда. Снимаем всё, что в службе поднято, затем удаляем объект.
    if (m_localServer) {
        m_localServer->releaseAbandonedSession(QStringLiteral("the service is stopping"));
        delete m_localServer;
        m_localServer = nullptr;
    }
    return result;
}
