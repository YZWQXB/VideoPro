#include "recordcleaner.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>

RecordCleanResult cleanupRecordings(const QString &dir, int keepDays, bool dryRun)
{
    RecordCleanResult result;

    const QDir root(dir);
    if (dir.isEmpty() || !root.exists())
    {
        qInfo("[record] 目录不存在，跳过清理: %s", qPrintable(dir));
        return result;
    }

    const int days = qMax(1, keepDays);
    const QDateTime deadline = QDateTime::currentDateTime().addDays(-days);

    // 先收集再删除：边遍历边删会让 QDirIterator 跳过相邻项
    QList<QFileInfo> expired;
    QDirIterator it(dir, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext())
    {
        const QFileInfo info(it.next());
        ++result.scanned;
        if (info.lastModified() < deadline)
            expired.append(info);
        else
            ++result.kept;
    }

    for (const QFileInfo &info : expired)
    {
        const QString path = info.absoluteFilePath();
        const qint64 size = info.size();
        if (dryRun)
        {
            ++result.deleted;          // dry-run 下 deleted 表示"将被删除"
            result.bytes += size;
            continue;
        }

        if (QFile::remove(path))
        {
            ++result.deleted;
            result.bytes += size;
            qInfo("[record] removed %s (%lld bytes, %s)",
                  qPrintable(info.fileName()), static_cast<long long>(size),
                  qPrintable(info.lastModified().toString(QStringLiteral("yyyy-MM-dd HH:mm"))));
        }
        else
        {
            qWarning("[record] remove failed: %s", qPrintable(path));
        }
    }

    qInfo("[record] cleanup done dir=%s keepDays=%d scanned=%d deleted=%d kept=%d bytes=%lld dryRun=%d",
          qPrintable(dir), days, result.scanned, result.deleted, result.kept,
          static_cast<long long>(result.bytes), int(dryRun));
    return result;
}
