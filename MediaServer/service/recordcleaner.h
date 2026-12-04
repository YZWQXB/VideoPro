#ifndef VPSERVER_RECORDCLEANER_H
#define VPSERVER_RECORDCLEANER_H

#include <QString>

/**
 * @brief 直播录像的生命周期清理
 *
 * nginx-rtmp 的 record all 会把每场直播落成 flv，只增不减，磁盘迟早被吃满。
 * 这里按"文件修改时间超过保留天数"删除，由服务端定时任务驱动，
 * 也可用 `videopro --cleanup-records` 手动跑（便于验证与运维）。
 */
struct RecordCleanResult
{
    int    scanned = 0;    ///< 扫描到的文件数
    int    deleted = 0;    ///< 已删除（dry-run 时为 0）
    int    kept = 0;       ///< 仍在保留期内
    qint64 bytes = 0;      ///< 本次删除释放的字节数
};

/// 递归扫描 dir，删除修改时间早于 keepDays 天的普通文件。
/// dir 不存在时返回空结果（首次部署还没录过，不算错误）。
RecordCleanResult cleanupRecordings(const QString &dir, int keepDays, bool dryRun);

#endif // VPSERVER_RECORDCLEANER_H
