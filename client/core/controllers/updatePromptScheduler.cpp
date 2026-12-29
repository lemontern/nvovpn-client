#include "updatePromptScheduler.h"

#include <QDateTime>
#include <QDebug>

UpdatePromptScheduler::UpdatePromptScheduler(QObject *parent) : UpdatePromptScheduler(Timing(), parent)
{
}

UpdatePromptScheduler::UpdatePromptScheduler(const Timing &timing, QObject *parent) : QObject(parent), m_timing(timing)
{
    m_tickTimer.setInterval(m_timing.tickMs);
    connect(&m_tickTimer, &QTimer::timeout, this, &UpdatePromptScheduler::onTick);

    m_quietTimer.setSingleShot(true);
    m_quietTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_quietTimer, &QTimer::timeout, this, &UpdatePromptScheduler::onQuietTimeout);

    m_quietSince.start();
}

qint64 UpdatePromptScheduler::nowUtcSecs() const
{
    return QDateTime::currentSecsSinceEpoch();
}

// Текущее время. Если часы перевели назад, сроки, посчитанные по прежним часам, оказались бы слишком далеко
// (после исправления неверной даты проверок не было бы до перезапуска) — подтягиваем их к новым часам.
qint64 UpdatePromptScheduler::clock()
{
    const qint64 now = nowUtcSecs();
    if (now < m_lastClock) {
        m_nextCheckAt = qMin(m_nextCheckAt, now + m_timing.recheckSecs);
        m_promptedAt = qMin(m_promptedAt, now);
    }
    m_lastClock = now;
    return now;
}

void UpdatePromptScheduler::start()
{
    if (m_started) {
        return;
    }
    m_started = true;

    // До итога первой проверки тик сам её не запускает: срок — как после удачной проверки.
    m_nextCheckAt = clock() + m_timing.recheckSecs;
    QTimer::singleShot(m_timing.startupDelayMs, this, &UpdatePromptScheduler::requestCheck);
    m_tickTimer.start();
}

void UpdatePromptScheduler::requestCheck()
{
    // Срок ставится сразу: если итог проверки почему-то не придёт, тик не станет просить её заново каждый раз.
    m_nextCheckAt = clock() + m_timing.retrySecs;
    emit checkRequested();
}

void UpdatePromptScheduler::onTick()
{
    if (clock() < m_nextCheckAt) {
        return;
    }
    qInfo().noquote() << "Обновление: повторная проверка версии";
    requestCheck();
}

void UpdatePromptScheduler::onCheckFinished(bool found, bool manual, const QString &error, const QString &version)
{
    const qint64 now = clock();
    // Неудачная проверка (ни один вход не ответил) повторяется раньше: после пробуждения сеть появляется не сразу.
    m_nextCheckAt = now + (error.isEmpty() ? m_timing.recheckSecs : m_timing.retrySecs);
    if (!found) {
        if (error.isEmpty() && m_promptPending) {
            // Удачная проверка новой версии не нашла: выпуск могли откатить. UpdateController после такой проверки
            // уже держит версию и ссылку из канала, и отложенное окно показало бы их — по «Обновить» поставилась бы
            // не новая версия. После неудачной проверки (сервер не ответил) прежние данные целы, окно продолжает ждать.
            m_promptPending = false;
            m_pendingVersion.clear();
            m_quietTimer.stop();
            qInfo().noquote() << "Обновление: ожидание окна снято — в канале нет новой версии";
        }
        return;
    }

    if (manual) {
        // Человек сам нажал «Проверить обновления» и смотрит на приложение: окно сразу, как и раньше.
        m_promptPending = false;
        m_quietTimer.stop();
        showPrompt(version);
        return;
    }

    if (version == m_promptedVersion && now - m_promptedAt < m_timing.sameVersionPauseSecs) {
        qInfo().noquote() << "Обновление: окно не показано — по версии" << version << "оно показывалось"
                          << (now - m_promptedAt) / 3600 << "ч назад";
        return;
    }

    m_promptPending = true;
    m_pendingVersion = version;
    if (!m_appVisible) {
        qInfo().noquote() << "Обновление: окно отложено — приложение не на экране, версия" << version;
    } else if (m_inProgress) {
        qInfo().noquote() << "Обновление: окно отложено — идёт подключение, версия" << version;
    }
    rearmQuietWait();
}

void UpdatePromptScheduler::setAppVisible(bool visible)
{
    if (m_appVisible == visible) {
        return;
    }
    m_appVisible = visible;
    if (visible) {
        // Человек только что открыл приложение: сначала дать ему сделать то, зачем он его открыл.
        m_quietSince.restart();
    }
    rearmQuietWait();
}

void UpdatePromptScheduler::setConnectionInProgress(bool inProgress)
{
    if (m_inProgress == inProgress) {
        return;
    }
    m_inProgress = inProgress;
    if (!inProgress) {
        // Между неудачной попыткой и следующей (например, уход с AmneziaWG на VLESS) слой ненадолго «отключён»:
        // тишина отсчитывается заново, и в такую паузу окно не попадает.
        m_quietSince.restart();
    }
    rearmQuietWait();
}

void UpdatePromptScheduler::noteConnectionActivity()
{
    m_quietSince.restart();
    rearmQuietWait();
}

// Ждёт остаток тишины, если окно ждёт показа и показу ничто не мешает; иначе ожидание снимается.
void UpdatePromptScheduler::rearmQuietWait()
{
    if (!m_promptPending || !m_appVisible || m_inProgress) {
        m_quietTimer.stop();
        return;
    }
    const qint64 quietFor = m_quietSince.elapsed();
    m_quietTimer.start(quietFor >= m_timing.quietMs ? 0 : int(m_timing.quietMs - quietFor));
}

void UpdatePromptScheduler::onQuietTimeout()
{
    if (!m_promptPending || !m_appVisible || m_inProgress) {
        return;
    }
    if (m_quietSince.elapsed() < m_timing.quietMs) {
        rearmQuietWait();   // таймер сработал чуть раньше срока
        return;
    }
    m_promptPending = false;
    showPrompt(m_pendingVersion);
}

void UpdatePromptScheduler::showPrompt(const QString &version)
{
    m_promptedVersion = version;
    m_promptedAt = clock();
    qInfo().noquote() << "Обновление: окно показано, версия" << version;
    emit promptRequested();
}
