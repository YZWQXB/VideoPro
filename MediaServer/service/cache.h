#ifndef VPSERVER_CACHE_H
#define VPSERVER_CACHE_H

#include <QByteArray>
#include <QElapsedTimer>
#include <QList>
#include <QString>
#include <QStringList>

struct redisContext;
struct redisReply;

/**
 * Redis 缓存封装（同步 hiredis + 短超时 + 熔断降级）。
 *
 * 背景见 docs/plans/2026-12-25-redis-cache-and-concurrency-plan.md：
 *  - 服务端是单线程事件循环，Redis 调用绝不能被网络抖动拖住：连接/读写超时都很短，
 *    连续失败后熔断一段时间，期间所有调用立即返回 false，调用方一律走 DB 降级路径。
 *  - 纯缓存：Redis 不持久化、全部键带 TTL，挂了业务只是变慢、不能出错。
 */
class Cache
{
public:
    static Cache &instance();

    /// 读取 config.ini 的 [cache] 段并探测一次连接（必须在 Db::open 之后调用）
    void init();

    bool enabled() const { return m_enabled; }
    /// 已启用且不在熔断期内（调用方据此决定要不要走缓存路径）
    bool usable() const;

    bool get(const QString &key, QString *value);
    bool setEx(const QString &key, const QString &value, int ttlSec);
    /// SET key value NX EX ttl；*wasSet=false 表示键已存在（没写进去）
    bool setNxEx(const QString &key, const QString &value, int ttlSec, bool *wasSet);
    bool incr(const QString &key, qint64 *value);
    bool incrBy(const QString &key, qint64 delta);
    bool expire(const QString &key, int ttlSec);
    bool del(const QString &key);
    bool sadd(const QString &key, const QString &member);
    bool srem(const QString &key, const QString &member);
    bool smembers(const QString &key, QStringList *members);
    /// 删除匹配 prefix* 的键（SCAN 迭代，不阻塞 Redis）
    int delByPrefix(const QString &prefix);
    /// 执行 Lua 脚本；keys/args 按顺序作为 KEYS/ARGV 传入
    bool eval(const QString &script, const QStringList &keys,
              const QStringList &args, QString *out);

    // ---- 业务失效助手（写视频后调用，避免各处散落 key 约定）----
    /// 列表响应 / 总数 / 推荐池全部失效（上传完成、转码完成、编辑、删除后）
    void invalidateVideoLists();
    /// 单条视频失效：详情 + 列表
    void invalidateVideo(qint64 vid);

private:
    Cache() = default;
    Cache(const Cache &) = delete;
    Cache &operator=(const Cache &) = delete;

    redisContext *conn();
    redisReply *raw(const QList<QByteArray> &argv);
    void closeConn();
    void markFailure();
    void markSuccess();
    qint64 nowMs() const;

    bool m_enabled = false;
    QString m_host;
    int m_port = 6379;
    redisContext *m_ctx = nullptr;
    int m_failStreak = 0;
    qint64 m_skipUntilMs = 0;
    QElapsedTimer m_clock;
};

#endif // VPSERVER_CACHE_H
