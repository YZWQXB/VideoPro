#include "urlhelper.h"

#include "../db/db.h"

namespace {

QString joinUrl(const QString &key, const QString &path)
{
    if (path.isEmpty())
        return QString();
    if (path.startsWith(QStringLiteral("http"), Qt::CaseInsensitive))
        return path;            // 兼容早期直接写绝对地址的数据

    QString base = Db::instance().configValue(key, QString()).toString();
    while (base.endsWith(QLatin1Char('/')))
        base.chop(1);
    return base + path;
}

} // namespace

QString mediaUrl(const QString &path)
{
    return joinUrl(QStringLiteral("media/publicBase"), path);
}

QString coverUrl(const QString &path)
{
    // coverBase 留空时退回 publicBase（全站 HTTPS 部署场景）
    const QString configured = Db::instance()
            .configValue(QStringLiteral("media/coverBase"), QString()).toString();
    if (configured.isEmpty())
        return joinUrl(QStringLiteral("media/publicBase"), path);
    return joinUrl(QStringLiteral("media/coverBase"), path);
}
