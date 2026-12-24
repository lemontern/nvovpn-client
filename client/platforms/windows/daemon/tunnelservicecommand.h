#ifndef TUNNELSERVICECOMMAND_H
#define TUNNELSERVICECOMMAND_H

#include <QString>

// NvoVPN: чья служба туннеля AmneziaWG.
//
// До версии 1.0.6.8 включительно NvoVPN создавал службу туннеля под тем же именем, что и оригинальный AmneziaVPN
// (AmneziaWGTunnel$AmneziaVPN). Теперь имя своё, но служба под прежним именем может остаться на компьютере от
// прежней версии NvoVPN — её надо снять. Если же её создал AmneziaVPN, это его работающий туннель, и трогать его
// нельзя. Различить можно только по командной строке службы: она начинается с пути к исполняемому файлу той
// службы, которая туннель создала («…\NvoVPN-service.exe» tunneldaemon «…»).
//
// Функция отвечает: запускает ли командная строка службы исполняемый файл с именем exeFileName (без каталога,
// без учёта регистра). Берётся только первый элемент строки — путь к файлу; имя, встретившееся дальше (в
// параметрах), не считается. Только QtCore: разбор проверяется и на стенде вне Windows.
inline bool tunnelServiceCommandRunsExe(const QString &commandLine, const QString &exeFileName)
{
    const QString command = commandLine.trimmed();
    if (command.isEmpty() || exeFileName.isEmpty()) {
        return false;
    }

    QString program;
    if (command.startsWith(QLatin1Char('"'))) {
        const qsizetype closing = command.indexOf(QLatin1Char('"'), 1);
        if (closing < 0) {
            return false;   // кавычка не закрыта: путь не разобрать, службу считаем чужой
        }
        program = command.mid(1, closing - 1);
    } else {
        // Путь без кавычек может содержать пробелы («C:\Program Files\…»): конец пути — первое «.exe», за которым
        // идёт пробел или конец строки.
        qsizetype end = -1;
        qsizetype from = 0;
        while (true) {
            const qsizetype dot = command.indexOf(QLatin1String(".exe"), from, Qt::CaseInsensitive);
            if (dot < 0) {
                break;
            }
            const qsizetype after = dot + 4;
            if (after == command.size() || command.at(after).isSpace()) {
                end = after;
                break;
            }
            from = after;
        }
        program = end > 0 ? command.left(end) : command.section(QLatin1Char(' '), 0, 0);
    }

    const qsizetype slash = qMax(program.lastIndexOf(QLatin1Char('/')), program.lastIndexOf(QLatin1Char('\\')));
    const QString fileName = program.mid(slash + 1).trimmed();
    return !fileName.isEmpty() && fileName.compare(exeFileName, Qt::CaseInsensitive) == 0;
}

#ifdef Q_OS_WIN
#include <QByteArray>
#include <windows.h>

// Командная строка службы, как она записана в диспетчере служб Windows. Пустая строка, если прочитать не удалось:
// такую службу вызывающий считает чужой и не трогает.
inline QString tunnelServiceCommandLine(SC_HANDLE service)
{
    DWORD needed = 0;
    if (QueryServiceConfigW(service, nullptr, 0, &needed) || GetLastError() != ERROR_INSUFFICIENT_BUFFER || needed == 0) {
        return QString();
    }
    QByteArray buffer(static_cast<int>(needed), 0);
    QUERY_SERVICE_CONFIGW *config = reinterpret_cast<QUERY_SERVICE_CONFIGW *>(buffer.data());
    if (!QueryServiceConfigW(service, config, needed, &needed) || config->lpBinaryPathName == nullptr) {
        return QString();
    }
    return QString::fromWCharArray(config->lpBinaryPathName);
}
#endif

#endif // TUNNELSERVICECOMMAND_H
