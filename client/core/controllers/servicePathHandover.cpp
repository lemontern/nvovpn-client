#include "servicePathHandover.h"

#include <QDebug>

ServicePathHandover::ServicePathHandover(QObject *parent) : ServicePathHandover(kAutoDeadlineMs, parent)
{
}

ServicePathHandover::ServicePathHandover(int autoDeadlineMs, QObject *parent) : QObject(parent)
{
    m_deadline.setSingleShot(true);
    m_deadline.setInterval(autoDeadlineMs);
    connect(&m_deadline, &QTimer::timeout, this, &ServicePathHandover::onDeadline);
}

void ServicePathHandover::begin(bool autoMode)
{
    m_active = true;
    if (autoMode) {
        m_deadline.start();
    } else {
        m_deadline.stop();
    }
}

void ServicePathHandover::switched()
{
    m_active = false;
    m_deadline.stop();
}

void ServicePathHandover::switchFailed()
{
    if (!m_active) {
        return;   // окно исхода уже не ждёт: срок вышел либо человек начал новое действие
    }
    m_active = false;
    m_deadline.stop();
    qInfo().noquote() << "Перебор путей в службе: ни один путь не поднялся, продолжает окно";
    emit pathsExhausted(true);
}

void ServicePathHandover::cancel()
{
    m_active = false;
    m_deadline.stop();
}

void ServicePathHandover::onDeadline()
{
    if (!m_active) {
        return;
    }
    m_active = false;
    qInfo().noquote() << "Перебор путей в службе: срок вышел, окно переходит к другому серверу";
    emit pathsExhausted(false);
}
