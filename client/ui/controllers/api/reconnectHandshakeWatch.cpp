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
    if (m_t.ladderMs.isEmpty()) {
        m_t.ladderMs = Timing().ladderMs;
    }
    for (int &ms : m_t.ladderMs) {
        ms = qMax(1, ms);
    }
    m_t.networkPollMs = qMax(1, m_t.networkPollMs);
    m_t.suspendSlackMs = qMax(0, m_t.suspendSlackMs);
    m_t.suspendGuardMs = qMax(1, m_t.suspendGuardMs);
    m_t.routeSettleMs = qMax(1, m_t.routeSettleMs);
    m_t.probeGuardMs = qMax(1, m_t.probeGuardMs);
    m_t.resumeGuardMs = qMax(1, m_t.resumeGuardMs);
}

bool ReconnectHandshakeWatch::checking() const
{
    return m_state == State::Suspending || m_state == State::Settling || m_state == State::Probing
            || m_state == State::Resuming;
}

int ReconnectHandshakeWatch::stepMs() const
{
    return m_t.ladderMs.at(qBound(0, m_step, int(m_t.ladderMs.size()) - 1));
}

// Во всех методах ниже таймер и состояние выставляются ДО сигнала: обработчик сигнала вправе тут же вызвать cancel(),
// layerChanged() или дать ответ, и после возврата из emit состояние больше не трогаем.

void ReconnectHandshakeWatch::reset()
{
    m_timer.stop();
    m_awaitingAnswer = false;
    m_leaveAfterResume = false;
    m_step = 0;
    m_state = State::Off;
}

void ReconnectHandshakeWatch::cancel()
{
    reset();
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

void ReconnectHandshakeWatch::startResume()
{
    m_state = State::Resuming;
    arm(m_t.resumeGuardMs);
    emit resumeWanted();
}

void ReconnectHandshakeWatch::layerChanged(bool reconnecting, bool eligible)
{
    if (m_state == State::Off) {
        if (reconnecting && eligible) {
            m_step = 0;
            m_leaveAfterResume = false;
            m_state = State::WaitingNetwork;
            m_sinceArm.invalidate();   // вопрос о сети задаётся не по таймеру: «сна» перед ним не было
            ask();
        }
        return;
    }
    if (!reconnecting) {
        // Слой ушёл из «переподключения»: рукопожатие пришло, туннель сняли либо начато новое подключение. Если в этот
        // миг туннель был остановлен шагом проверки, им уже распорядилась та операция слоя, что сменила состояние.
        reset();
        return;
    }
    if (eligible) {
        // Повторный сигнал при тех же условиях отсчёт не продлевает и шаг не сбивает. Если условия пропадали
        // посреди шага и вернулись раньше, чем слой ответил, шаг идёт дальше как обычный.
        m_leaveAfterResume = false;
        return;
    }
    // Условия срока перестали выполняться (сменили режим маскировки, вышли из аккаунта), а слой ещё переподключает.
    switch (m_state) {
    case State::WaitingNetwork:
    case State::Counting:
        reset();   // туннель не трогали: срок просто снят
        return;
    case State::Suspending:
    case State::Resuming:
        m_leaveAfterResume = true;   // туннель останавливается либо уже запускается: дождёмся ответа слоя
        return;
    case State::Settling:
    case State::Probing:
        // Туннель остановлен нами, а уходить с него уже нельзя: оставлять его остановленным тоже нельзя.
        m_leaveAfterResume = true;
        startResume();
        return;
    case State::Off:
        return;
    }
}

void ReconnectHandshakeWatch::onTimer()
{
    switch (m_state) {
    case State::Off:
        return;
    case State::Suspending:
        // Слой так и не ответил. Дальше без его ответа идти нельзя: туннель может быть ещё поднят. Считаем это
        // отказом — возвращаемся к отсчёту и просим снова. Если ответ «остановлен» всё же придёт позже, оркестратор
        // увидит, что его уже не ждут, и попросит запустить туннель; сам слой остановленным туннель тоже не оставит.
        suspended(false);
        return;
    case State::WaitingNetwork:
    case State::Counting:
        ask();
        return;
    case State::Settling:
        m_state = State::Probing;
        arm(m_t.probeGuardMs);
        emit probeWanted();
        return;
    case State::Probing:
        startResume();   // ответа о проверке нет вовсе — уходить некуда
        return;
    case State::Resuming:
        reset();
        emit resumeFailed();
        return;
    }
}

void ReconnectHandshakeWatch::suspended(bool ok)
{
    if (m_state != State::Suspending) {
        return;   // ответа никто не ждёт: шаг отменён
    }
    if (!ok) {
        // Слой отказал: он занят другой операцией либо уже не в «переподключении» (тогда следом придёт layerChanged()
        // и всё сбросит). Туннель не тронут.
        if (m_leaveAfterResume) {
            reset();   // условия срока за это время пропали: срок снят
            return;
        }
        // Возвращаемся к отсчёту; срок уже вышел, так что попытка повторится со следующим вопросом о сети.
        m_state = State::Counting;
        arm(m_t.networkPollMs);
        return;
    }
    if (m_leaveAfterResume) {
        startResume();   // пока туннель останавливался, условия срока пропали
        return;
    }
    m_state = State::Settling;
    arm(m_t.routeSettleMs);
}

void ReconnectHandshakeWatch::probeAnswer(bool apiReachable)
{
    if (m_state != State::Probing) {
        return;   // ответа никто не ждёт: шаг отменён либо уже решён
    }
    if (!apiReachable) {
        startResume();
        return;
    }
    reset();
    emit fallbackWanted();
}

void ReconnectHandshakeWatch::resumed(bool ok)
{
    if (m_state != State::Resuming) {
        return;
    }
    if (!ok || m_leaveAfterResume) {
        // «Нет» — туннелем распорядилась другая операция слоя (о новом состоянии сообщит layerChanged()) либо запуск
        // не удался (слой объявил ошибку сам). Условия пропали — туннель запущен, срок больше не ведём.
        reset();
        return;
    }
    // Туннель снова ждёт рукопожатие: срок идёт со следующей ступени.
    m_step = qMin(m_step + 1, int(m_t.ladderMs.size()) - 1);
    m_state = State::WaitingNetwork;
    m_sinceArm.invalidate();   // вопрос о сети задаётся не по таймеру: «сна» перед ним не было
    ask();
}

void ReconnectHandshakeWatch::networkAnswer(bool present)
{
    if (!m_awaitingAnswer || (m_state != State::WaitingNetwork && m_state != State::Counting)) {
        return;   // ответа никто не ждёт: срок сняли, пока оркестратор проверял сеть
    }
    m_awaitingAnswer = false;

    // Таймер сработал намного позже, чем был взведён: устройство спало (либо поток надолго замер). Слой в
    // «переподключении» новый сигнал пробуждения не замечает, эпизод остаётся прежним — но сеть после сна, скорее
    // всего, уже другая, и ждать в ней срок дальней ступени (до пяти минут) незачем: лестница начинается заново.
    const bool slept = m_sinceArm.isValid() && m_sinceArm.elapsed() > 3LL * m_armedMs + m_t.suspendSlackMs;
    if (slept) {
        m_step = 0;
    }
    if (!present) {
        // Сети нет: отсчитанное не в счёт, ждём сеть и начнём заново.
        m_state = State::WaitingNetwork;
        arm(m_t.networkPollMs);
        return;
    }
    const int limitMs = stepMs();
    if (m_state == State::WaitingNetwork) {
        m_state = State::Counting;
        m_counting.start();
        arm(qMin(m_t.networkPollMs, limitMs));
        return;
    }
    // Counting: сеть есть. Время сна в срок не идёт — иначе после пробуждения срок вышел бы сразу, не дав
    // рукопожатию ни секунды.
    if (slept) {
        m_counting.start();
        arm(qMin(m_t.networkPollMs, limitMs));
        return;
    }
    const qint64 left = limitMs - m_counting.elapsed();
    if (left > 0) {
        arm(int(qMin<qint64>(m_t.networkPollMs, left)));
        return;
    }
    // Срок вышел при наличии сети: шаг проверки.
    m_state = State::Suspending;
    arm(m_t.suspendGuardMs);
    emit suspendWanted();
}

#endif // AMNEZIA_DESKTOP
