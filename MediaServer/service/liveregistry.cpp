#include "liveregistry.h"

#include <QDebug>
#include <QJsonObject>
#include <QRegularExpression>

namespace {

/// 流名约定 u<uid>_<publishKey>；解析不出 uid 就返回 0（回调仍放行，只是房间信息不全）
qint64 uidFromStreamName(const QString &name)
{
    static const QRegularExpression re(QStringLiteral("^u(\\d+)_"));
    const QRegularExpressionMatch m = re.match(name);
    if (!m.hasMatch())
        return 0;
    return m.captured(1).toLongLong();
}

} // namespace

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
    entry.uid = uidFromStreamName(streamName);
    entry.startedAt = QDateTime::currentDateTime();
    entry.title = m_pendingTitles.take(entry.uid);   // 开播前设置的标题只生效一次

    m_entries.insert(streamName, entry);
    qInfo("[live] publish started: %s uid=%lld (total=%d)",
          qPrintable(streamName), static_cast<long long>(entry.uid), int(m_entries.size()));
    emit roomStarted(entry.name, entry.uid, entry.title);
}

void LiveRegistry::publishStopped(const QString &streamName)
{
    if (m_entries.remove(streamName) > 0)
    {
        qInfo("[live] publish stopped: %s (total=%d)", qPrintable(streamName), int(m_entries.size()));
        emit roomStopped(streamName);
    }
}

void LiveRegistry::setTitle(qint64 uid, const QString &title)
{
    if (uid <= 0 || title.trimmed().isEmpty())
        return;
    const QString cleaned = title.trimmed().left(48);

    // 已在播：直接改现成房间；还没开播：先存着，等 publishStarted 取用
    for (auto it = m_entries.begin(); it != m_entries.end(); ++it)
    {
        if (it.value().uid == uid)
        {
            it.value().title = cleaned;
            return;
        }
    }
    m_pendingTitles.insert(uid, cleaned);
}

int LiveRegistry::join(const QString &streamName, qint64 uid)
{
    auto it = m_entries.find(streamName);
    if (it == m_entries.end())
        return -1;                 // 房间不在播，调用方回错误码

    if (uid > 0)
        it.value().audience.insert(uid);
    const int total = it.value().audience.size();
    emit viewersChanged(streamName, total);
    return total;
}

int LiveRegistry::leave(const QString &streamName, qint64 uid)
{
    auto it = m_entries.find(streamName);
    if (it == m_entries.end())
        return -1;

    if (uid > 0)
        it.value().audience.remove(uid);
    const int total = it.value().audience.size();
    emit viewersChanged(streamName, total);
    return total;
}

bool LiveRegistry::contains(const QString &streamName) const
{
    return m_entries.contains(streamName);
}

QJsonArray LiveRegistry::snapshot() const
{
    QJsonArray items;
    const QDateTime now = QDateTime::currentDateTime();

    for (auto it = m_entries.constBegin(); it != m_entries.constEnd(); ++it)
    {
        // 超过 6 小时还没收到 done 的，判定为僵尸（服务端重启/断流没回调）
        if (it.value().startedAt.secsTo(now) > 6 * 3600)
            continue;

        QJsonObject item;
        item.insert(QStringLiteral("name"), it.value().name);
        item.insert(QStringLiteral("uid"), static_cast<double>(it.value().uid));
        item.insert(QStringLiteral("title"), it.value().title);
        item.insert(QStringLiteral("viewers"), it.value().audience.size());
        item.insert(QStringLiteral("startedAt"),
                    it.value().startedAt.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
        item.insert(QStringLiteral("ageSeconds"), static_cast<int>(it.value().startedAt.secsTo(now)));
        items.append(item);
    }
    return items;
}
