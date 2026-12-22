#ifndef RECONNECTHANDSHAKEWATCH_H
#define RECONNECTHANDSHAKEWATCH_H

#ifdef AMNEZIA_DESKTOP

#include <QElapsedTimer>
#include <QObject>
#include <QTimer>

// Срок на рукопожатие AmneziaWG при переподключении (22.12.2026; настольные сборки со службой).
//
// Зачем. После сна или смены сети слой подключения сам снимает и поднимает тот же туннель («переподключение»).
// Сторож рукопожатия оркестратора взводится только при новом подключении через сервер, а сторож живости сессии во
// время переподключения молчит. Если рукопожатие AmneziaWG после этого так и не пришло (в новой сети режут UDP,
// сервер недоступен), приложение показывало «Переподключение…» без срока и на запасной протокол не уходило.
//
// Что делает. Пока идёт переподключение, отсчитывает срок handshakeMs — но только то время, когда у устройства есть
// сеть: сразу после пробуждения её может не быть несколько секунд, а без сети уходить на другой протокол бессмысленно
// (запрос к серверу не пройдёт, и человек останется отключённым, хотя с возвратом сети туннель поднялся бы сам).
// Сеть пропала — отсчёт начинается заново, когда она вернётся. Срок вышел при наличии сети — сигнал expired():
// оркестратор уходит на запасной протокол тем же путём, что и при новом подключении.
//
// Класс — только автомат и таймер: сети и туннеля он не касается. Есть ли сеть, отвечает оркестратор на сигнал
// networkCheckWanted() вызовом networkAnswer(). Поэтому автомат проверяется отдельно от приложения и на коротких
// интервалах.
class ReconnectHandshakeWatch : public QObject
{
    Q_OBJECT

public:
    enum class State {
        Off,              // переподключения нет либо срок уже вышел
        WaitingNetwork,   // переподключение идёт, сети у устройства нет: ждём её
        Counting,         // переподключение идёт, сеть есть: отсчитываем срок
    };
    Q_ENUM(State)

    struct Timing {
        int handshakeMs = 12000;     // сколько ждём рукопожатие при наличии сети (AmneziaWG повторяет его раз в ~5 с)
        int networkPollMs = 2000;    // как часто спрашиваем о сети
        int suspendSlackMs = 3000;   // таймер опоздал больше чем на это (сверх тройного интервала) — устройство спало
    };

    explicit ReconnectHandshakeWatch(QObject *parent = nullptr);

    void setTiming(const Timing &timing);
    Timing timing() const { return m_t; }
    State state() const { return m_state; }
    bool active() const { return m_state != State::Off; }

public slots:
    void start();                       // началось переподключение туннеля AmneziaWG; повторный вызов отсчёт не сбрасывает
    void stop();                        // «подключено», отключение, ошибка, новая попытка либо уход уже идёт
    void networkAnswer(bool present);   // ответ на networkCheckWanted()

signals:
    void networkCheckWanted();          // есть ли сейчас у устройства сеть, кроме самого туннеля?
    void expired();                     // срок вышел при наличии сети, рукопожатия нет

private:
    void arm(int ms);
    void ask();
    void onTimer();

    Timing m_t;
    State m_state = State::Off;
    QTimer m_timer;
    QElapsedTimer m_counting;           // сколько уже отсчитано при наличии сети
    QElapsedTimer m_sinceArm;           // сколько прошло с последнего взвода таймера
    int m_armedMs = 0;                  // на сколько он был взведён
    bool m_awaitingAnswer = false;
};

#endif // AMNEZIA_DESKTOP

#endif // RECONNECTHANDSHAKEWATCH_H
