#include "cache.h"

#include "../db/db.h"

#include <QDebug>

#include <hiredis/hiredis.h>

#include <vector>

namespace {

constexpr int kConnectTimeoutMs = 100;   // 连接超时：Redis 是本机服务，100ms 足够
constexpr int kIoTimeoutMs = 150;        // 读写超时：卡住就慢请求，不能拖死事件循环
constexpr int kFailThreshold = 5;        // 连续失败达到该次数进入长熔断
constexpr int kSlowSkipMs = 1000;        // 失败初期：每秒最多重试一次
constexpr int kLongSkipMs = 10000;       // 连续失败后：熔断 10 秒

} // namespace

Cache &Cache::instance()
{
    static Cache c;
    return c;
}

qint64 Cache::nowMs() const
{
    return m_clock.isValid() ? m_clock.elapsed() : 0;
}

void Cache::init()
{
    m_clock.start();
    m_enabled = Db::instance()
            .configValue(QStringLiteral("cache/enabled"), 1).toInt() != 0;
    m_host = Db::instance()
            .configValue(QStringLiteral("cache/host"), QStringLiteral("127.0.0.1")).toString();
    m_port = Db::instance()
            .configValue(QStringLiteral("cache/port"), 6379).toInt();

    closeConn();
    m_failStreak = 0;
    m_skipUntilMs = 0;

    if (!m_enabled)
    {
        qInfo("[cache] disabled by config (cache/enabled=0)");
        return;
    }

    // 启动时探测一次。失败不退出：后续调用会自动重连，期间业务走 DB。
    if (conn() == nullptr)
    {
        qWarning("[cache] Redis %s:%d 暂不可用，业务读将走 DB 降级",
                 qPrintable(m_host), m_port);
        return;
    }
    QList<QByteArray> argv;
    argv << QByteArrayLiteral("PING");
    redisReply *r = raw(argv);
    const bool ok = r != nullptr && r->type == REDIS_REPLY_STATUS
            && QByteArray(r->str, int(r->len)) == QByteArrayLiteral("PONG");
    if (r != nullptr)
        freeReplyObject(r);
    if (ok)
        qInfo("[cache] connected %s:%d", qPrintable(m_host), m_port);
}

bool Cache::usable() const
{
    return m_enabled && nowMs() >= m_skipUntilMs;
}

redisContext *Cache::conn()
{
    if (m_ctx != nullptr)
        return m_ctx;
    if (!usable())
        return nullptr;

    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = kConnectTimeoutMs * 1000;
    m_ctx = redisConnectWithTimeout(m_host.toUtf8().constData(), m_port, tv);
    if (m_ctx == nullptr)
    {
        // hiredis 分配失败（几乎不会发生），按失败计数
        markFailure();
        return nullptr;
    }
    if (m_ctx->err != 0)
    {
        qWarning("[cache] connect %s:%d failed: %s",
                 qPrintable(m_host), m_port, m_ctx->errstr);
        closeConn();
        markFailure();
        return nullptr;
    }

    struct timeval io;
    io.tv_sec = 0;
    io.tv_usec = kIoTimeoutMs * 1000;
    redisSetTimeout(m_ctx, io);
    return m_ctx;
}

void Cache::closeConn()
{
    if (m_ctx != nullptr)
    {
        redisFree(m_ctx);
        m_ctx = nullptr;
    }
}

redisReply *Cache::raw(const QList<QByteArray> &argv)
{
    if (argv.isEmpty())
        return nullptr;
    redisContext *c = conn();
    if (c == nullptr)
        return nullptr;

    std::vector<const char *> ptrs;
    std::vector<size_t> lens;
    ptrs.reserve(size_t(argv.size()));
    lens.reserve(size_t(argv.size()));
    for (const QByteArray &a : argv)
    {
        ptrs.push_back(a.constData());
        lens.push_back(size_t(a.size()));
    }

    redisReply *reply = static_cast<redisReply *>(
                redisCommandArgv(c, int(argv.size()), ptrs.data(), lens.data()));
    if (reply == nullptr || c->err != 0)
    {
        qWarning("[cache] %s failed: %s", argv.first().constData(),
                 reply != nullptr ? c->errstr : "no reply");
        if (reply != nullptr)
            freeReplyObject(reply);
        closeConn();                  // 出错后连接状态不可信，直接丢弃下次重连
        markFailure();
        return nullptr;
    }
    markSuccess();
    return reply;
}

void Cache::markFailure()
{
    ++m_failStreak;
    // 失败初期每秒最多试一次；连续失败达到阈值后熔断 10 秒。
    // 熔断期间 usable()==false，所有调用方直接走 DB，不再碰网络。
    m_skipUntilMs = nowMs() + (m_failStreak >= kFailThreshold ? kLongSkipMs : kSlowSkipMs);
    if (m_failStreak == kFailThreshold)
        qWarning("[cache] Redis 连续失败 %d 次，熔断 %d 秒，期间走 DB 降级",
                 m_failStreak, kLongSkipMs / 1000);
}

void Cache::markSuccess()
{
    if (m_failStreak > 0)
        qInfo("[cache] Redis 恢复（此前连续失败 %d 次）", m_failStreak);
    m_failStreak = 0;
    m_skipUntilMs = 0;
}

bool Cache::get(const QString &key, QString *value)
{
    QList<QByteArray> argv;
    argv << QByteArrayLiteral("GET") << key.toUtf8();
    redisReply *r = raw(argv);
    if (r == nullptr)
        return false;

    bool ok = false;
    if (r->type == REDIS_REPLY_STRING)
    {
        if (value != nullptr)
            *value = QString::fromUtf8(r->str, int(r->len));
        ok = true;
    }
    freeReplyObject(r);
    return ok;
}

bool Cache::setEx(const QString &key, const QString &value, int ttlSec)
{
    if (ttlSec <= 0)
        ttlSec = 1;
    QList<QByteArray> argv;
    argv << QByteArrayLiteral("SET") << key.toUtf8() << value.toUtf8()
         << QByteArrayLiteral("EX") << QByteArray::number(ttlSec);
    redisReply *r = raw(argv);
    if (r == nullptr)
        return false;
    const bool ok = r->type == REDIS_REPLY_STATUS;
    freeReplyObject(r);
    return ok;
}

bool Cache::setNxEx(const QString &key, const QString &value, int ttlSec, bool *wasSet)
{
    if (ttlSec <= 0)
        ttlSec = 1;
    if (wasSet != nullptr)
        *wasSet = false;
    QList<QByteArray> argv;
    argv << QByteArrayLiteral("SET") << key.toUtf8() << value.toUtf8()
         << QByteArrayLiteral("NX") << QByteArrayLiteral("EX") << QByteArray::number(ttlSec);
    redisReply *r = raw(argv);
    if (r == nullptr)
        return false;

    bool ok = false;
    if (r->type == REDIS_REPLY_STATUS)
    {
        ok = true;                                  // 写入成功
        if (wasSet != nullptr)
            *wasSet = true;
    }
    else if (r->type == REDIS_REPLY_NIL)
    {
        ok = true;                                  // 键已存在，未写入
    }
    freeReplyObject(r);
    return ok;
}

bool Cache::incr(const QString &key, qint64 *value)
{
    QList<QByteArray> argv;
    argv << QByteArrayLiteral("INCR") << key.toUtf8();
    redisReply *r = raw(argv);
    if (r == nullptr)
        return false;
    bool ok = false;
    if (r->type == REDIS_REPLY_INTEGER)
    {
        if (value != nullptr)
            *value = r->integer;
        ok = true;
    }
    freeReplyObject(r);
    return ok;
}

bool Cache::incrBy(const QString &key, qint64 delta)
{
    QList<QByteArray> argv;
    argv << QByteArrayLiteral("INCRBY") << key.toUtf8() << QByteArray::number(delta);
    redisReply *r = raw(argv);
    if (r == nullptr)
        return false;
    const bool ok = r->type == REDIS_REPLY_INTEGER;
    freeReplyObject(r);
    return ok;
}

bool Cache::expire(const QString &key, int ttlSec)
{
    if (ttlSec <= 0)
        ttlSec = 1;
    QList<QByteArray> argv;
    argv << QByteArrayLiteral("EXPIRE") << key.toUtf8() << QByteArray::number(ttlSec);
    redisReply *r = raw(argv);
    if (r == nullptr)
        return false;
    const bool ok = r->type == REDIS_REPLY_INTEGER && r->integer == 1;
    freeReplyObject(r);
    return ok;
}

bool Cache::del(const QString &key)
{
    QList<QByteArray> argv;
    argv << QByteArrayLiteral("DEL") << key.toUtf8();
    redisReply *r = raw(argv);
    if (r == nullptr)
        return false;
    const bool ok = r->type == REDIS_REPLY_INTEGER;
    freeReplyObject(r);
    return ok;
}

bool Cache::sadd(const QString &key, const QString &member)
{
    QList<QByteArray> argv;
    argv << QByteArrayLiteral("SADD") << key.toUtf8() << member.toUtf8();
    redisReply *r = raw(argv);
    if (r == nullptr)
        return false;
    const bool ok = r->type == REDIS_REPLY_INTEGER;
    freeReplyObject(r);
    return ok;
}

bool Cache::srem(const QString &key, const QString &member)
{
    QList<QByteArray> argv;
    argv << QByteArrayLiteral("SREM") << key.toUtf8() << member.toUtf8();
    redisReply *r = raw(argv);
    if (r == nullptr)
        return false;
    const bool ok = r->type == REDIS_REPLY_INTEGER;
    freeReplyObject(r);
    return ok;
}

bool Cache::smembers(const QString &key, QStringList *members)
{
    QList<QByteArray> argv;
    argv << QByteArrayLiteral("SMEMBERS") << key.toUtf8();
    redisReply *r = raw(argv);
    if (r == nullptr)
        return false;
    bool ok = false;
    if (r->type == REDIS_REPLY_ARRAY)
    {
        if (members != nullptr)
        {
            members->clear();
            for (size_t i = 0; i < r->elements; ++i)
            {
                const redisReply *e = r->element[i];
                if (e->type == REDIS_REPLY_STRING)
                    members->append(QString::fromUtf8(e->str, int(e->len)));
            }
        }
        ok = true;
    }
    freeReplyObject(r);
    return ok;
}

int Cache::delByPrefix(const QString &prefix)
{
    if (!usable())
        return 0;

    int removed = 0;
    QByteArray cursor = "0";
    const QByteArray pattern = prefix.toUtf8() + '*';
    do
    {
        QList<QByteArray> argv;
        argv << QByteArrayLiteral("SCAN") << cursor << QByteArrayLiteral("MATCH")
             << pattern << QByteArrayLiteral("COUNT") << QByteArrayLiteral("200");
        redisReply *r = raw(argv);
        if (r == nullptr)
            break;
        if (r->type != REDIS_REPLY_ARRAY || r->elements != 2
                || r->element[0]->type != REDIS_REPLY_STRING
                || r->element[1]->type != REDIS_REPLY_ARRAY)
        {
            freeReplyObject(r);
            break;
        }
        cursor = QByteArray(r->element[0]->str, int(r->element[0]->len));
        const redisReply *keys = r->element[1];
        for (size_t i = 0; i < keys->elements; ++i)
        {
            const redisReply *k = keys->element[i];
            if (k->type != REDIS_REPLY_STRING)
                continue;
            QList<QByteArray> d;
            d << QByteArrayLiteral("DEL") << QByteArray(k->str, int(k->len));
            redisReply *dr = raw(d);
            if (dr != nullptr)
            {
                if (dr->type == REDIS_REPLY_INTEGER)
                    removed += int(dr->integer);
                freeReplyObject(dr);
            }
        }
        freeReplyObject(r);
    } while (cursor != "0");      // SCAN 迭代到游标 0 结束
    return removed;
}

bool Cache::eval(const QString &script, const QStringList &keys,
                 const QStringList &args, QString *out)
{
    if (out != nullptr)
        out->clear();

    QList<QByteArray> argv;
    argv << QByteArrayLiteral("EVAL") << script.toUtf8()
         << QByteArray::number(keys.size());
    for (const QString &k : keys)
        argv << k.toUtf8();
    for (const QString &a : args)
        argv << a.toUtf8();

    redisReply *r = raw(argv);
    if (r == nullptr)
        return false;

    bool ok = false;
    if (r->type == REDIS_REPLY_STRING)
    {
        if (out != nullptr)
            *out = QString::fromUtf8(r->str, int(r->len));
        ok = true;
    }
    else if (r->type == REDIS_REPLY_INTEGER)
    {
        if (out != nullptr)
            *out = QString::number(r->integer);
        ok = true;
    }
    else if (r->type == REDIS_REPLY_NIL)
    {
        ok = true;                    // 无返回值（键不存在等）
    }
    freeReplyObject(r);
    return ok;
}

void Cache::invalidateVideoLists()
{
    if (!usable())
        return;
    delByPrefix(QStringLiteral("vp:ls:"));
    delByPrefix(QStringLiteral("vp:total:"));
    del(QStringLiteral("vp:rec:pool"));
}

void Cache::invalidateVideo(qint64 vid)
{
    if (!usable())
        return;
    del(QStringLiteral("vp:detail:%1").arg(vid));
    invalidateVideoLists();
}
