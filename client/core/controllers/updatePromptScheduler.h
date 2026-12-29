#ifndef UPDATEPROMPTSCHEDULER_H
#define UPDATEPROMPTSCHEDULER_H

#include <QElapsedTimer>
#include <QObject>
#include <QString>
#include <QTimer>

// Когда проверять новую версию и когда показывать окно обновления.
//
// Раньше версия проверялась один раз за запуск приложения, через 8 секунд после старта. Кто держит приложение
// открытым сутками (в трее, ноутбук засыпает и просыпается), об обновлении не узнавал до перезапуска.
//
// Проверка. Первая — через startupDelayMs после start(), дальше тик раз в tickMs сравнивает время по часам (UTC)
// со сроком следующей проверки: после удачной проверки срок через recheckSecs, после неудачной — через retrySecs.
// Сравниваются именно часы, а не прошедшее время таймера: во сне оно стоит, и после пробуждения проверка
// опоздала бы на длину сна.
//
// Окно. Ручная проверка («Проверить обновления») показывает окно сразу. Найденное автоматической проверкой
// обновление показывается, когда одновременно:
//   - приложение на экране (setAppVisible): окно, открытое в свёрнутом приложении, никто не увидит;
//   - подключение не в переходном состоянии (setConnectionInProgress);
//   - после последнего события (приложение вышло на экран, подключение успокоилось, человек нажал кнопку
//     подключения, начался или закончился запрос к серверу — noteConnectionActivity) прошло quietMs.
// Окно по одной и той же версии автоматическая проверка показывает не чаще раза в sameVersionPauseSecs; срок
// считается от показа. Всё хранится в памяти процесса: после перезапуска приложения окно показывается снова.
// Если, пока окно ждало показа, удачная проверка новой версии уже не нашла (выпуск откатили), ожидание снимается.
//
// Класс намеренно знает только про Qt Core: его файлы собираются отдельно от приложения в проверочной модели.
class UpdatePromptScheduler : public QObject
{
    Q_OBJECT
public:
    struct Timing {
        int startupDelayMs = 8000;                    // первая проверка после запуска
        int tickMs = 10 * 60 * 1000;                  // как часто смотреть на часы
        qint64 recheckSecs = 12 * 60 * 60;            // следующая проверка после удачной
        qint64 retrySecs = 60 * 60;                   // следующая проверка после неудачной
        qint64 sameVersionPauseSecs = 24 * 60 * 60;   // пауза между показами окна по одной версии
        int quietMs = 5000;                           // тишина перед показом окна
    };

    explicit UpdatePromptScheduler(QObject *parent = nullptr);
    explicit UpdatePromptScheduler(const Timing &timing, QObject *parent = nullptr);

    void start();

public slots:
    void setAppVisible(bool visible);
    void setConnectionInProgress(bool inProgress);
    void noteConnectionActivity();
    // Итог любой проверки версии, автоматической или ручной. version — версия из ответа сервера.
    void onCheckFinished(bool found, bool manual, const QString &error, const QString &version);

signals:
    void checkRequested();
    void promptRequested();

protected:
    virtual qint64 nowUtcSecs() const;   // в проверочной модели подменяется

private slots:
    void onTick();
    void onQuietTimeout();

private:
    qint64 clock();
    void requestCheck();
    void rearmQuietWait();
    void showPrompt(const QString &version);

    Timing m_timing;
    QTimer m_tickTimer;
    QTimer m_quietTimer;
    QElapsedTimer m_quietSince;       // сколько длится тишина

    bool m_started = false;
    bool m_appVisible = false;
    bool m_inProgress = false;

    qint64 m_lastClock = 0;           // часы при прошлом чтении: по ним видно, что время перевели назад
    qint64 m_nextCheckAt = 0;         // срок следующей проверки, секунды UTC

    bool m_promptPending = false;     // обновление найдено, окно ждёт условий показа
    QString m_pendingVersion;
    QString m_promptedVersion;        // по какой версии окно показывалось последним
    qint64 m_promptedAt = 0;          // и когда, секунды UTC
};

#endif // UPDATEPROMPTSCHEDULER_H
