#ifndef VPSERVER_LIVEREGISTRY_H
#define VPSERVER_LIVEREGISTRY_H

#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QString>

/**
 * @brief 在播房间表（纯内存）
 *
 * 由 nginx 的 on_publish / on_publish_done 回调写入和删除。
 * 不解析 nginx 的 /stat 页面，省掉一个模块依赖，也避免再去解析 XML。
 */
class LiveRegistry
{
public:
    static LiveRegistry &instance();

    void publishStarted(const QString &streamName);
    void publishStopped(const QString &streamName);

    /// 超过 6 小时还没收到 done 的，判定为僵尸（服务端重启/断流没回调）
    QJsonArray snapshot() const;

private:
    LiveRegistry() = default;

    struct Entry
    {
        QString   name;
        QDateTime startedAt;
    };

    mutable QHash<QString, Entry> m_entries;
};

#endif // VPSERVER_LIVEREGISTRY_H
