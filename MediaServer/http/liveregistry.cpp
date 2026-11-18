#include "liveregistry.h"

#include <QDebug>
#include <QJsonObject>

LiveRegistry &LiveRegistry::instance()
{
    static LiveRegistry instance;
    return instance;
}

void LiveRegistry::publishStarted(const QString &streamName)
{
    if (streamName.isEmpty())
        return;
    Entry entry;
    entry.name = streamName;
    entry.startedAt = QDateTime::currentDateTime();
    m_entries.insert(streamName, entry);
    qInfo("[live] publish started: %s (total=%d)", qPrintable(streamName), int(m_entries.size()));
}

void LiveRegistry::publishStopped(const QString &streamName)
{
    if (m_entries.remove(streamName) > 0)
        qInfo("[live] publish stopped: %s (total=%d)", qPrintable(streamName), int(m_entries.size()));
}

QJsonArray LiveRegistry::snapshot() const
{
    QJsonArray items;
    const QDateTime now = QDateTime::currentDateTime();

    for (auto it = m_entries.constBegin(); it != m_entries.constEnd(); ++it)
    {
        if (it.value().startedAt.secsTo(now) > 6 * 3600)
            continue;   // 僵尸房间不展示

        QJsonObject item;
        item.insert(QStringLiteral("name"), it.value().name);
        item.insert(QStringLiteral("title"), it.value().name);
        item.insert(QStringLiteral("startedAt"),
                    it.value().startedAt.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
        items.append(item);
    }
    return items;
}
