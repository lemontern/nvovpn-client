#include "reconnectHandshakeWatch.h"

#ifdef AMNEZIA_DESKTOP

ReconnectHandshakeWatch::ReconnectHandshakeWatch(QObject *parent) : QObject(parent)
{
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, &ReconnectHandshakeWatch::onTimer);
}

void ReconnectHandshakeWatch::setTiming(const Timing &timing)
{
    m_t = timing;
    m_t.handshakeMs = qMax(1, m_t.handshakeMs);
    m_t.networkPollMs = qMax(1, m_t.networkPollMs);
    m_t.suspendSlackMs = qMax(0, m_t.suspendSlackMs);
}

// Во всех методах ниже таймер и состояние выставляются ДО сигнала: обработчик сигнала вправе тут же вызвать stop()
// или networkAnswer(), и после возврата из emit состояние больше не трогаем.

void ReconnectHandshakeWatch::start()
{
    if (m_state != State::Off) {
        return;   // срок уже идёт: повторное «переподключение» его не продлевает
    }
    m_state = State::WaitingNetwork;
    ask();
}

void ReconnectHandshakeWatch::stop()
{
    m_timer.stop();
    m_awaitingAnswer = false;
    m_state = State::Off;
}

void ReconnectHandshakeWatch::arm(int ms)
{
    m_armedMs = ms;
    m_sinceArm.start();
    m_timer.start(ms);
}

void ReconnectHandshakeWatch::ask()
{
    m_timer.stop();
    m_awaitingAnswer = true;
    emit networkCheckWanted();
}

void ReconnectHandshakeWatch::onTimer()
{
    if (m_state == State::Off) {
        return;
    }
    ask();
}

void ReconnectHandshakeWatch::networkAnswer(bool present)
{
    if (!m_awaitingAnswer || m_state == State::Off) {
        return;   // ответа никто не ждёт: срок сняли, пока оркестратор проверял сеть
    }
    m_awaitingAnswer = false;

    if (!present) {
        // Сети нет: отсчитанное не в счёт, ждём сеть и начнём заново.
        m_state = State::WaitingNetwork;
        arm(m_t.networkPollMs);
        return;
    }
    if (m_state == State::WaitingNetwork) {
        m_state = State::Counting;
        m_counting.start();
        arm(qMin(m_t.networkPollMs, m_t.handshakeMs));
        return;
    }
    // Counting: сеть есть. Если таймер сработал намного позже, чем был взведён, устройство спало (либо поток надолго
    // замер): время сна в срок не идёт — иначе после пробуждения срок вышел бы сразу, не дав рукопожатию ни секунды.
    if (m_sinceArm.isValid() && m_sinceArm.elapsed() > 3LL * m_armedMs + m_t.suspendSlackMs) {
        m_counting.start();
        arm(qMin(m_t.networkPollMs, m_t.handshakeMs));
        return;
    }
    // Проверяем, вышел ли срок.
    const qint64 left = m_t.handshakeMs - m_counting.elapsed();
    if (left > 0) {
        arm(int(qMin<qint64>(m_t.networkPollMs, left)));
        return;
    }
    m_state = State::Off;
    emit expired();
}

#endif // AMNEZIA_DESKTOP
