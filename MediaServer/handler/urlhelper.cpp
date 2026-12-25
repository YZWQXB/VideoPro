#include "urlhelper.h"

#include "../db/db.h"

#include <QFileInfo>
#include <QDateTime>

namespace {

/**
 * 配置缓存。
 *
 * 为什么需要：configValue() 每次都会构造 QSettings 重新解析 config.ini。
 * 列表接口一个响应要拼 12 条 item 的 cover+hls 地址，等于每个请求解析 24 次文件，
 * 实测因此多花 ~8ms/请求（总处理 10.8ms，其中 SQL 只有 1.3ms）。
 * 这里按 config.ini 的 mtime 做失效判断：改配置无需重启，正常请求只做一次 stat。
 */
struct BaseCache {
    QString publicBase;
    QString coverBase;
    QDateTime mtime;
    bool loaded = false;
};

BaseCache &cache()
{
    static BaseCache c;
    return c;
}

void refreshIfStale()
{
    BaseCache &c = cache();
    const QString path = Db::instance().iniPath();
    const QDateTime mtime = path.isEmpty() ? QDateTime()
                                           : QFileInfo(path).lastModified();
    if (c.loaded && mtime == c.mtime)
        return;                       // 配置没动，直接用缓存

    c.publicBase = Db::instance()
            .configValue(QStringLiteral("media/publicBase"), QString()).toString();
    c.coverBase = Db::instance()
            .configValue(QStringLiteral("media/coverBase"), QString()).toString();
    c.mtime = mtime;
    c.loaded = true;
}

QString joinWith(const QString &base, const QString &path)
{
    if (path.isEmpty())
        return QString();
    if (path.startsWith(QStringLiteral("http"), Qt::CaseInsensitive))
        return path;            // 兼容早期直接写绝对地址的数据
    if (base.isEmpty())
        return path;

    QString trimmed = base;
    while (trimmed.endsWith(QLatin1Char('/')))
        trimmed.chop(1);
    return trimmed + path;
}

} // namespace

QString mediaUrl(const QString &path)
{
    refreshIfStale();
    return joinWith(cache().publicBase, path);
}

QString publicBase()
{
    refreshIfStale();
    QString base = cache().publicBase;
    while (base.endsWith(QLatin1Char('/')))
        base.chop(1);
    return base;
}

QString coverUrl(const QString &path)
{
    refreshIfStale();
    // coverBase 留空时退回 publicBase（全站 HTTPS 部署场景）
    const BaseCache &c = cache();
    return joinWith(c.coverBase.isEmpty() ? c.publicBase : c.coverBase, path);
}
