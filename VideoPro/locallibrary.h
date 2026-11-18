#ifndef LOCALLIBRARY_H
#define LOCALLIBRARY_H

#include <QList>
#include <QMetaType>
#include <QObject>
#include <QSqlDatabase>
#include <QString>

/// 本地媒体库里的一条记录
struct LocalVideo
{
    QString path;
    QString title;
    int     duration = 0;   // 秒
    qint64  size = 0;
    qint64  mtime = 0;      // 秒级时间戳，增量扫描用
    int     progress = 0;   // 上次看到第几秒
};

/**
 * @brief 本地媒体库（SQLite）
 *
 * 只记录本机视频，不联网也能用。库文件放在 AppDataLocation，
 * 不写安装目录（Program Files 下不可写）。
 */
class LocalLibrary : public QObject
{
    Q_OBJECT

public:
    explicit LocalLibrary(QObject *parent = nullptr);

    bool open(QString *error = nullptr);
    QList<LocalVideo> list() const;

    /// 插入或更新一条（按 path 唯一），返回 true 表示是新插入的
    bool upsert(const LocalVideo &video);
    bool contains(const QString &path) const;
    void upsertProgress(const QString &path, int seconds);
    int progressOf(const QString &path) const;
    void remove(const QString &path);

private:
    QSqlDatabase m_db;
    QString      m_connection;
};

// 跨线程信号要传 LocalVideo，必须先声明元类型
Q_DECLARE_METATYPE(LocalVideo)

#endif // LOCALLIBRARY_H