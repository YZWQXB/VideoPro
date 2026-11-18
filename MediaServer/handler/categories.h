#ifndef VPSERVER_CATEGORIES_H
#define VPSERVER_CATEGORIES_H

#include <QString>
#include <QStringList>

/**
 * @brief 视频分类白名单
 *
 * 上传时必须显式选一个（服务端强制校验，不收 "rec" 之类的旧值）。
 * 落盘统一用英文 code：`/var/media/categories/<code>/`（源文件）、
 * `/var/media/hls/<code>/<vid>/`（切片），避免中文路径在 ffmpeg / nginx 里踩编码坑。
 * 中文名只在展示层用。
 */
namespace categories {

inline QStringList all()
{
    return QStringList{
        QStringLiteral("animation"),
        QStringLiteral("knowledge"),
        QStringLiteral("music"),
        QStringLiteral("game"),
        QStringLiteral("tech"),
        QStringLiteral("entertainment")
    };
}

inline bool isValid(const QString &code)
{
    return all().contains(code);
}

inline QString displayName(const QString &code)
{
    if (code == QLatin1String("animation"))
        return QStringLiteral("动画");
    if (code == QLatin1String("knowledge"))
        return QStringLiteral("知识");
    if (code == QLatin1String("music"))
        return QStringLiteral("音乐");
    if (code == QLatin1String("game"))
        return QStringLiteral("游戏");
    if (code == QLatin1String("tech"))
        return QStringLiteral("科技");
    if (code == QLatin1String("entertainment"))
        return QStringLiteral("娱乐");
    return code;
}

/// 源文件目录：/var/media/categories/<code>
inline QString sourceDir(const QString &mediaRoot, const QString &code)
{
    return mediaRoot + QStringLiteral("/categories/") + code;
}

/// 切片目录：/var/media/hls/<code>/<vid>
inline QString hlsDir(const QString &mediaRoot, const QString &code, qint64 vid)
{
    return QStringLiteral("%1/hls/%2/%3").arg(mediaRoot, code).arg(vid);
}

/// 对外地址（相对 publicBase）：/hls/<code>/<vid>/index.m3u8
inline QString hlsUrl(const QString &code, qint64 vid)
{
    return QStringLiteral("/hls/%1/%2/index.m3u8").arg(code).arg(vid);
}

} // namespace categories

#endif // VPSERVER_CATEGORIES_H
