#ifndef VPSERVER_VIDEOHANDLER_H
#define VPSERVER_VIDEOHANDLER_H

#include "protocol.h"

class ClientSession;

namespace videohandler {

/// 列表：分页 + 分类 + 关键字。首页/搜索/电视页共用这一条
void handleVideoList(const vp::Frame &frame, ClientSession *session);

/// 详情：单条元数据
void handleVideoDetail(const vp::Frame &frame, ClientSession *session);

/// 首页推荐：每次 6 条，跨全部分类随机；body 里的 exclude 是上一批 id
void handleRecommend(const vp::Frame &frame, ClientSession *session);

/// 编辑视频：标题/分类/描述/状态；改分类会同步搬移磁盘目录
void handleVideoUpdate(const vp::Frame &frame, ClientSession *session);

/// 删除视频：先删库，再清理 HLS 目录、源文件、封面
void handleVideoDelete(const vp::Frame &frame, ClientSession *session);

/// 重试转码：把失败任务状态置回 0 并重新入队
void handleVideoRetry(const vp::Frame &frame, ClientSession *session);

/// 观看上报：播放开始时把 views + 1（5 分钟内同人同片去重）
void handleViewReport(const vp::Frame &frame, ClientSession *session);

/// 正在直播的房间（数据来自 nginx 回调写入的内存表）
void handleLiveList(const vp::Frame &frame, ClientSession *session);

/// 进入直播间：观看人数 +1（同一用户幂等）
void handleLiveJoin(const vp::Frame &frame, ClientSession *session);

/// 离开直播间：观看人数 -1
void handleLiveLeave(const vp::Frame &frame, ClientSession *session);

/// 把 Redis 里累计的观看数增量批量回写 MySQL（定时器 + 退出时各调一次）
void flushViewCounts();

} // namespace videohandler

#endif // VPSERVER_VIDEOHANDLER_H
