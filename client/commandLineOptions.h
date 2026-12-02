#ifndef COMMANDLINEOPTIONS_H
#define COMMANDLINEOPTIONS_H

// Параметры командной строки приложения — в одном месте, чтобы набор можно было проверить отдельно.
// NvoVPN: принимаются только --autostart (его ставит автозапуск, ui/utils/qAutoStart.cpp) и --cleanup.
// Подключение и добавление конфигурации делаются только из интерфейса приложения.

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QString>

namespace amnezia {
namespace commandLine {

inline QCommandLineOption autostartOption()
{
    return QCommandLineOption({ QStringLiteral("a"), QStringLiteral("autostart") }, QStringLiteral("System autostart"));
}

inline QCommandLineOption cleanupOption()
{
    return QCommandLineOption({ QStringLiteral("c"), QStringLiteral("cleanup") }, QStringLiteral("Cleanup logs"));
}

// Весь набор параметров приложения.
inline void addOptions(QCommandLineParser &parser, const QCommandLineOption &autostart, const QCommandLineOption &cleanup)
{
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addOption(autostart);
    parser.addOption(cleanup);
}

} // namespace commandLine
} // namespace amnezia

#endif // COMMANDLINEOPTIONS_H
