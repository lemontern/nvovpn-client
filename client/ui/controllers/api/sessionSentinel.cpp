#include "sessionSentinel.h"

SessionSentinel::SessionSentinel(QObject *parent) : QObject(parent)
{
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, &SessionSentinel::onTimer);
    m_holdRecheckMs = m_t.holdRecheckMs;
}

void SessionSentinel::setTiming(const Timing &timing)
{
    m_t = timing;
    m_t.confirmRounds = qMax(1, m_t.confirmRounds);
    m_holdRecheckMs = m_t.holdRecheckMs;
}

void SessionSentinel::setState(State state)
{
    if (m_state != state) {
        m_state = state;
        emit stateChanged(state);
    }
}

// Во всех методах ниже таймер и состояние выставляются ДО сигнала: обработчик сигнала вправе тут же вызвать
// disarm() или другой наш метод, и после возврата из emit состояние больше не трогаем.

void SessionSentinel::arm()
{
    if (switching()) {
        return;   // туннель сейчас снят нами: «жив» в этот миг может сказать только опоздавший ответ
    }
    m_timer.stop();
    m_fails = 0;
    m_awaiting = false;
    m_holdRecheckMs = m_t.holdRecheckMs;
    setState(State::Idle);
    m_timer.start(m_t.idleMs);
}

void SessionSentinel::disarm()
{
    m_timer.stop();
    m_fails = 0;
    m_awaiting = false;
    setState(State::Off);
}

void SessionSentinel::suspect()
{
    if (switching() || m_state == State::Holding) {
        return;   // уже разбираемся либо ждём сеть: ещё одна молчащая проба ничего не добавляет
    }
    m_timer.stop();
    m_awaiting = false;
    if (m_state != State::Probing) {
        m_fails = 0;
        setState(State::Probing);
    }
    noteFail();
}

void SessionSentinel::tunnelProbeResult(bool alive)
{
    if (m_state == State::Holding) {
        if (alive) {
            arm();   // сеть вернулась, данные идут
        }
        return;      // молчание в ожидании сети — не новость: следующую пробу спросит таймер
    }
    if (m_state != State::Probing || !m_awaiting) {
        return;      // опоздавший или лишний ответ
    }
    m_awaiting = false;
    m_timer.stop();
    if (alive) {
        arm();
        return;
    }
    noteFail();
}

void SessionSentinel::noteFail()
{
    if (++m_fails >= m_t.confirmRounds) {
        beginTeardown();
        return;
    }
    m_timer.start(m_t.confirmGapMs);   // следующую подтверждающую пробу спросит таймер
}

void SessionSentinel::askProbe()
{
    m_awaiting = true;
    m_timer.start(m_t.probeGuardMs);
    emit tunnelProbeWanted();
}

void SessionSentinel::beginTeardown()
{
    m_awaiting = false;
    m_fails = 0;
    setState(State::Teardown);
    m_timer.start(m_t.routeRestoreMs);
    emit teardownWanted();
}

void SessionSentinel::enterHolding()
{
    setState(State::Holding);
    m_holdClock.restart();
    m_timer.start(m_t.holdProbeMs);
}

void SessionSentinel::noNetwork()
{
    if (m_state != State::Teardown) {
        return;
    }
    enterHolding();   // туннель не трогали: поднимать нечего, просто ждём сеть
}

void SessionSentinel::directProbeResult(bool online)
{
    if (m_state != State::DirectCheck) {
        return;
    }
    m_timer.stop();
    if (online) {
        setState(State::Off);   // исход подъёма судит оркестратор; после удачной пробы он взведёт нас снова
        emit raiseWanted(true);
        return;
    }
    enterHolding();
    emit raiseWanted(false);
}

void SessionSentinel::onTimer()
{
    switch (m_state) {
    case State::Idle:
        m_fails = 0;
        setState(State::Probing);
        askProbe();
        break;
    case State::Probing:
        if (m_awaiting) {
            // Ответ на пробу так и не пришёл: оркестратор её не отправлял (туннель в это время поднимался или менялся).
            // Это не отказ пробы — начинаем отсчёт заново.
            arm();
        } else {
            askProbe();   // истекла пауза между подтверждающими пробами
        }
        break;
    case State::Teardown:
        setState(State::DirectCheck);
        m_timer.start(m_t.directGuardMs);
        emit directProbeWanted();
        break;
    case State::DirectCheck:
        // Ответа нет. Безопасная сторона — «сети нет»: путь не меняем, поднимаем его обратно и ждём.
        directProbeResult(false);
        break;
    case State::Holding:
        if (m_holdClock.elapsed() >= m_holdRecheckMs) {
            // Ждём долго. Сеть могла вернуться, а путь — и правда умереть: повторяем шаг 2, каждый раз вдвое реже.
            m_holdRecheckMs = int(qMin<qint64>(qint64(m_holdRecheckMs) * 2, m_t.holdRecheckMaxMs));
            beginTeardown();
        } else {
            m_timer.start(m_t.holdProbeMs);
            emit tunnelProbeWanted();
        }
        break;
    case State::Off:
        break;
    }
}
