#ifndef VPSERVER_SOCIALHANDLER_H
#define VPSERVER_SOCIALHANDLER_H

#include "protocol.h"

class ClientSession;

namespace socialhandler {

/// 收藏/取消收藏（同一个命令，靠当前状态翻转）
void handleFavToggle(const vp::Frame &frame, ClientSession *session);
void handleFavList(const vp::Frame &frame, ClientSession *session);

/// 上报观看进度（只会前进，回拖不会把进度改小）
void handleHistoryReport(const vp::Frame &frame, ClientSession *session);
void handleHistoryList(const vp::Frame &frame, ClientSession *session);

/// 删除一条观看历史（vid>0）或清空（vid=0）
void handleHistoryDelete(const vp::Frame &frame, ClientSession *session);

} // namespace socialhandler

#endif // VPSERVER_SOCIALHANDLER_H
