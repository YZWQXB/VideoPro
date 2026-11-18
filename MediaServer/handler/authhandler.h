#ifndef VPSERVER_AUTHHANDLER_H
#define VPSERVER_AUTHHANDLER_H

#include "protocol.h"

class ClientSession;

namespace authhandler {

void handleRegister(const vp::Frame &frame, ClientSession *session);
void handleLogin(const vp::Frame &frame, ClientSession *session);
void handleLogout(const vp::Frame &frame, ClientSession *session);
void handleHeartbeat(const vp::Frame &frame, ClientSession *session);

} // namespace authhandler

#endif // VPSERVER_AUTHHANDLER_H
