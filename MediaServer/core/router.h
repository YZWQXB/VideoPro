#ifndef VPSERVER_ROUTER_H
#define VPSERVER_ROUTER_H

#include <QJsonObject>
#include <QString>

#include "protocol.h"

class ClientSession;

/**
 * @brief 命令码 → handler 的映射
 *
 * 响应码统一用「请求码 | 0x8000」，这样两端不需要维护两张表。
 * 未注册的命令一律回 ERR_BAD_PARAM 并记日志，不静默丢弃——静默丢包最难查。
 */
namespace router {

void dispatch(const vp::Frame &frame, ClientSession *session);

/// 成功回包：body 里补上 code=0
void reply(ClientSession *session, quint16 requestCmd, QJsonObject body);

/// 失败回包：{ code, msg }
void replyError(ClientSession *session, quint16 requestCmd, int code, const QString &message);

/**
 * @brief 校验请求里的 token，并确认它属于当前连接
 *
 * 通过时把 uid 写进 *uid；失败时已经回过 1004，调用方直接 return 即可。
 */
bool requireAuth(const vp::Frame &frame, ClientSession *session, qint64 *uid);

/// 从请求 body 里取 token
QString tokenOf(const vp::Frame &frame);

} // namespace router

#endif // VPSERVER_ROUTER_H
