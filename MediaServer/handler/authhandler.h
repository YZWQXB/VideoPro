#ifndef VPSERVER_AUTHHANDLER_H
#define VPSERVER_AUTHHANDLER_H

#include "protocol.h"

class ClientSession;

namespace authhandler {

void handleRegister(const vp::Frame &frame, ClientSession *session);
void handleLogin(const vp::Frame &frame, ClientSession *session);
void handleLogout(const vp::Frame &frame, ClientSession *session);
void handleHeartbeat(const vp::Frame &frame, ClientSession *session);

/// 换一张一次性推流凭证（登录时已下发一张，用掉后靠这个再取）
void handlePushTicket(const vp::Frame &frame, ClientSession *session);

} // namespace authhandler

#endif // VPSERVER_AUTHHANDLER_H
