#ifndef VPSERVER_LIVEREGISTRY_H
#define VPSERVER_LIVEREGISTRY_H

#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QJsonArray>
#include <QSet>
#include <QString>

/**
 * @brief 在播房间表（纯内存）
 *
 * 由 nginx 的 on_publish / on_publish_done 回调写入和删除。
 * 不解析 nginx 的 /stat 页面，省掉一个模块依赖，也避免再去解析 XML。
 *
 * 房间状态（标题、观看人数）都在这里维护，handler 只负责拼协议字段，
 * 避免"谁能看/多少人在看"散落到多个 handler 里各算一遍。
 */
class LiveRegistry : public QObject
{
    Q_OBJECT

public:
    static LiveRegistry &instance();

    /// 开播：从流名 u<uid>_<key> 解析主播 uid，观看人数归零
    void publishStarted(const QString &streamName);
    void publishStopped(const QString &streamName);

    /// 主播开播前设置的标题；未设置时由 handler 用"xx的直播间"兜底
    void setTitle(qint64 uid, const QString &title);

    /// 进房/退房：返回最新观看人数；同一 uid 重复进房不重复计数
    int join(const QString &streamName, qint64 uid);
    int leave(const QString &streamName, qint64 uid);

    /// 当前是否在播（join/leave 用来校验房间有效性）
    bool contains(const QString &streamName) const;

    /// 房间快照：streamName / uid / title / viewers / startedAt
    QJsonArray snapshot() const;

signals:
    /// 开播/下播/人数变化：WebSocket 推送端就靠这三个信号广播给客户端
    void roomStarted(const QString &name, qint64 uid, const QString &title);
    void roomStopped(const QString &name);
    void viewersChanged(const QString &name, int viewers);

private:
    explicit LiveRegistry(QObject *parent = nullptr) : QObject(parent) {}

    struct Entry
    {
        QString      name;
        qint64       uid = 0;
        QString      title;
        QDateTime    startedAt;
        QSet<qint64> audience;   ///< 房间内用户，观看人数 = audience.size()
    };

    mutable QHash<QString, Entry> m_entries;
    QHash<qint64, QString> m_pendingTitles;   ///< 开播前先设好的标题
};

#endif // VPSERVER_LIVEREGISTRY_H
