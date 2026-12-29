#include "ui/models/newsModel.h"
#include "core/repositories/secureAppSettingsRepository.h"
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QQmlEngine>
#include <QStandardPaths>
#include <algorithm>

NewsModel::NewsModel(SecureAppSettingsRepository* appSettingsRepository, QObject *parent)
    : QAbstractListModel(parent), m_appSettingsRepository(appSettingsRepository)
{
    loadReadIds();
}

int NewsModel::rowCount(const QModelIndex &parent) const
{
    Q_UNUSED(parent);
    return m_items.size();
}

QVariant NewsModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_items.size())
        return QVariant();

    const NewsItem &item = m_items.at(index.row());
    switch (role) {
    case IdRole: return item.id;
    case TitleRole: return item.title;
    case ContentRole: return item.content;
    case TimestampRole: return item.timestamp.toLocalTime().toString(Qt::ISODate);
    case IsReadRole: return m_readIds.contains(item.id);
    case IsProcessedRole: return index.row() == m_processedIndex;
    case IsUpdateRole: return item.isUpdate;
    default: return QVariant();
    }
}

QHash<int, QByteArray> NewsModel::roleNames() const
{
    QHash<int, QByteArray> roles;
    roles[IdRole] = "id";
    roles[TitleRole] = "title";
    roles[ContentRole] = "content";
    roles[TimestampRole] = "timestamp";
    roles[IsReadRole] = "read";
    roles[IsProcessedRole] = "isProcessed";
    roles[IsUpdateRole] = "isUpdate";
    return roles;
}

void NewsModel::markAsRead(int index)
{
    if (index < 0 || index >= m_items.size())
        return;

    const QString &itemId = m_items.at(index).id;
    if (itemId.isEmpty() || m_readIds.contains(itemId))
        return;

    m_readIds.insert(itemId);
    saveReadIds();

    QModelIndex idx = createIndex(index, 0);
    emit dataChanged(idx, idx, { IsReadRole });
    emit hasUnreadChanged();
}

void NewsModel::markUpdateAsSkipped()
{
    if (!m_updateItem.has_value())
        return;

    const QString updateId = m_updateItem->id;
    if (updateId.isEmpty())
        return;

    for (int i = 0; i < m_items.size(); ++i) {
        if (m_items.at(i).id == updateId) {
            markAsRead(i);
            break;
        }
    }
}

int NewsModel::processedIndex() const
{
    return m_processedIndex;
}

void NewsModel::setProcessedIndex(int index)
{
    if (index < 0 || index >= m_items.size() || m_processedIndex == index)
        return;
    m_processedIndex = index;
    emit processedIndexChanged(index);
}

void NewsModel::setNewsList(const QJsonArray &serverItems)
{
    QVector<NewsItem> updatedItems;
    updatedItems.reserve(serverItems.size());

    for (const QJsonValue &value : serverItems) {
        if (!value.isObject())
            continue;

        const QJsonObject object = value.toObject();

        NewsItem item;
        item.id = object.value("id").toString();
        if (item.id.isEmpty())
            continue;
        item.title = object.value("title").toString();
        item.content = object.value("content").toString();
        item.timestamp = QDateTime::fromString(object.value("timestamp").toString(), Qt::ISODate);
        item.isUpdate = false;

        updatedItems.append(item);
    }

    m_apiItems = updatedItems;
    updateModel();
}

void NewsModel::setUpdateNotification(const QString &id, const QString &title, const QString &content)
{
    if (id.isEmpty())
        return;

    NewsItem updateItem;
    updateItem.id = id;
    updateItem.title = title;
    updateItem.content = content;
    updateItem.timestamp = QDateTime::currentDateTimeUtc();
    updateItem.isUpdate = true;

    // 29.12.2026: запись об обновлении всегда первая строка. Когда она появляется, остальные строки сдвигаются на одну,
    // и номер открытой записи сдвигается вместе с ними (раньше он начинал указывать на соседнюю запись).
    const bool shiftProcessed = !m_updateItem.has_value() && m_processedIndex >= 0;
    if (shiftProcessed)
        ++m_processedIndex;

    m_updateItem = updateItem;
    updateModel();
    if (shiftProcessed)
        emit processedIndexChanged(m_processedIndex);
}

// 29.12.2026: в новостях не больше одной записи об обновлении, и только о версии, которая сейчас в канале и новее
// установленной. Удачная проверка новой версии не нашла (выпуск откатили) — запись снимается. Отметка «прочитано»
// хранится по id записи и остаётся: если ту же версию вернут в канал, запись появится с прежней отметкой.
void NewsModel::clearUpdateNotification()
{
    if (!m_updateItem.has_value())
        return;

    if (m_items.isEmpty() || !m_items.first().isUpdate) {
        // Запись об обновлении не первой строкой — такого быть не должно (см. updateModel); собираем список заново.
        m_updateItem.reset();
        updateModel();
        return;
    }

    beginRemoveRows(QModelIndex(), 0, 0);
    m_items.removeFirst();
    m_updateItem.reset();
    // Номер открытой записи — номер строки: остальные строки поднялись на одну. Если открыта была сама запись об
    // обновлении, открытой больше не считается ни одна строка; страница записи при этом показывает свою копию данных, и
    // сигнал ей не посылается: по нему она перечитала бы пустоту.
    const bool sameItemStillProcessed = m_processedIndex > 0;
    m_processedIndex = sameItemStillProcessed ? m_processedIndex - 1 : -1;
    endRemoveRows();

    if (sameItemStillProcessed)
        emit processedIndexChanged(m_processedIndex);
    emit hasUnreadChanged();
}

void NewsModel::updateModel()
{
    beginResetModel();
    m_items = m_apiItems;
    std::sort(m_items.begin(), m_items.end(), [](const NewsItem &a, const NewsItem &b) { return a.timestamp > b.timestamp; });
    if (m_updateItem.has_value()) {
        m_items.prepend(*m_updateItem);
    }
    endResetModel();
    emit hasUnreadChanged();
}

bool NewsModel::hasUnread() const
{
    for (const NewsItem &item : m_items) {
        if (!m_readIds.contains(item.id))
            return true;
    }
    return false;
}

void NewsModel::loadReadIds()
{
    QStringList ids = m_appSettingsRepository->getReadNewsIds();
    m_readIds = QSet<QString>(ids.begin(), ids.end());
}

void NewsModel::saveReadIds() const
{
    m_appSettingsRepository->setReadNewsIds(QStringList(m_readIds.begin(), m_readIds.end()));
}
