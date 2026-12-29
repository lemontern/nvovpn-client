#ifndef SERVICEPATHHANDOVER_H
#define SERVICEPATHHANDOVER_H

#include <QObject>
#include <QTimer>

// Окно отдало перебор путей службе Android и ждёт исхода.
//
// На Android запасные пути одного сервера перебирает служба. Когда проба окна сразу после подключения не проходит,
// окно сообщает об этом службе (AndroidController::reportTunnelDead) и вызывает begin(). Дальше возможны три исхода:
//   - служба перешла на рабочий путь — switched(): ожидание закончено, делать ничего не нужно;
//   - служба сообщила, что не поднялся ни один путь, и сняла VPN — switchFailed(): сигнал pathsExhausted(true).
//     Общей ошибки служба при этом не шлёт: перебор начат по сообщению окна, и исход человеку показывает оно;
//   - в «Авто» служба не уложилась в срок — сигнал pathsExhausted(false): туннель ещё предстоит снять.
// По сигналу окно продолжает так же, как до появления этой передачи: в «Авто» просит другой сервер, при выбранной
// стране показывает ошибку.
//
// Срок есть только в «Авто»: там есть другой сервер, и ждать перебора всех путей мёртвого сервера незачем. При
// выбранной стране другого сервера нет, поэтому служба пробует все пути, сколько бы это ни заняло.
//
// Класс знает только про Qt Core: его файлы собираются отдельно от приложения в проверочной модели.
class ServicePathHandover : public QObject
{
    Q_OBJECT
public:
    static constexpr int kAutoDeadlineMs = 30000;

    explicit ServicePathHandover(QObject *parent = nullptr);
    explicit ServicePathHandover(int autoDeadlineMs, QObject *parent = nullptr);

    bool active() const { return m_active; }

public slots:
    void begin(bool autoMode);
    void switched();
    void switchFailed();
    void cancel();   // действие человека или новая попытка подключения: исход перебора больше не нужен

signals:
    void pathsExhausted(bool tunnelDown);

private slots:
    void onDeadline();

private:
    QTimer m_deadline;
    bool m_active = false;
};

#endif // SERVICEPATHHANDOVER_H
