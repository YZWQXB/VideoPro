#include "router.h"
#include "clientsession.h"

#include "../db/db.h"
#include "../service/cache.h"
#include "../handler/authhandler.h"
#include "../handler/socialhandler.h"
#include "../handler/uploadhandler.h"
#include "../handler/videohandler.h"

#include <QDebug>
#include <QJsonDocument>
#include <QSqlError>
#include <QSqlQuery>

namespace {

using Handler = void (*)(const vp::Frame &, ClientSession *);

/// 只放真正实现了的命令；没实现的命令走默认分支回 1001
const QHash<quint16, Handler> &handlerTable()
{
    static const QHash<quint16, Handler> table = {
        { vp::C2S_REGISTER,  &authhandler::handleRegister },
        { vp::C2S_LOGIN,     &authhandler::handleLogin },
        { vp::C2S_LOGOUT,    &authhandler::handleLogout },
        { vp::C2S_HEARTBEAT, &authhandler::handleHeartbeat },
        { vp::C2S_PUSH_TICKET, &authhandler::handlePushTicket },
        { vp::C2S_VIDEO_LIST,   &videohandler::handleVideoList },
        { vp::C2S_VIDEO_DETAIL, &videohandler::handleVideoDetail },
        { vp::C2S_RECOMMEND,    &videohandler::handleRecommend },
        { vp::C2S_VIDEO_UPDATE, &videohandler::handleVideoUpdate },
        { vp::C2S_VIDEO_DELETE, &videohandler::handleVideoDelete },
        { vp::C2S_VIDEO_RETRY,  &videohandler::handleVideoRetry },
        { vp::C2S_VIEW_REPORT,  &videohandler::handleViewReport },
        { vp::C2S_LIVE_LIST,    &videohandler::handleLiveList },
        { vp::C2S_LIVE_JOIN,    &videohandler::handleLiveJoin },
        { vp::C2S_LIVE_LEAVE,   &videohandler::handleLiveLeave },
        { vp::C2S_UPLOAD_INIT,   &uploadhandler::handleInit },
        { vp::C2S_UPLOAD_CHUNK,  &uploadhandler::handleChunk },
        { vp::C2S_UPLOAD_FINISH, &uploadhandler::handleFinish },
        { vp::C2S_FAV_TOGGLE,     &socialhandler::handleFavToggle },
        { vp::C2S_FAV_LIST,       &socialhandler::handleFavList },
        { vp::C2S_HISTORY_REPORT, &socialhandler::handleHistoryReport },
        { vp::C2S_HISTORY_LIST,   &socialhandler::handleHistoryList },
        { vp::C2S_HISTORY_DELETE, &socialhandler::handleHistoryDelete }
    };
    return table;
}

QJsonObject parseBody(const vp::Frame &frame, bool *ok)
{
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(frame.body, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
    {
        *ok = frame.body.isEmpty();   // 空 body 视为空对象，允许
        return QJsonObject();
    }
    *ok = true;
    return doc.object();
}

} // namespace

void router::dispatch(const vp::Frame &frame, ClientSession *session)
{
    const Handler handler = handlerTable().value(frame.cmd, nullptr);
    if (handler == nullptr)
    {
        qWarning("[router] unknown cmd 0x%04x from %s",
                 frame.cmd, qPrintable(session->peer()));
        replyError(session, frame.cmd, vp::ERR_BAD_PARAM,
                   QStringLiteral("unknown cmd 0x%1").arg(frame.cmd, 4, 16, QLatin1Char('0')));
        return;
    }

    // 上传分片的 body 是「JSON头 \n 二进制」，整体不是合法 JSON，
    // 交给 handler 自己切分；其余命令仍然走统一校验。
    if (frame.cmd == vp::C2S_UPLOAD_CHUNK)
    {
        handler(frame, session);
        return;
    }

    bool bodyOk = false;
    parseBody(frame, &bodyOk);
    if (!bodyOk)
    {
        replyError(session, frame.cmd, vp::ERR_BAD_PARAM, QStringLiteral("body 不是合法 JSON"));
        return;
    }

    handler(frame, session);
}

void router::reply(ClientSession *session, quint16 requestCmd, QJsonObject body)
{
    body.insert(QStringLiteral("code"), int(vp::ERR_OK));
    session->send(quint16(requestCmd | 0x8000), body);
}

void router::replyError(ClientSession *session, quint16 requestCmd, int code, const QString &message)
{
    QJsonObject body;
    body.insert(QStringLiteral("code"), code);
    body.insert(QStringLiteral("msg"), message);
    session->send(quint16(requestCmd | 0x8000), body);
    qWarning("[router] cmd 0x%04x -> %d (%s)",
             requestCmd, code, qPrintable(message));
}

QString router::tokenOf(const vp::Frame &frame)
{
    // 分片帧的 body 是「JSON头 \n 二进制」，只能取 \n 之前那一段
    QByteArray json = frame.body;
    const int newline = json.indexOf('\n');
    if (newline > 0)
        json = json.left(newline);

    return QJsonDocument::fromJson(json).object().value(QStringLiteral("token")).toString();
}

bool router::requireAuth(const vp::Frame &frame, ClientSession *session, qint64 *uid)
{
    const QString token = tokenOf(frame);
    if (token.isEmpty())
    {
        replyError(session, frame.cmd, vp::ERR_TOKEN_INVALID, QStringLiteral("缺少 token"));
        return false;
    }

    // 会话级缓存：同一条连接、同一个 token，60 秒内不再查库。
    // 之前每个请求都要 SELECT 一次 session_token，占掉心跳这类轻请求一半以上的耗时。
    // 60 秒是我们能接受的"token 已过期但连接还没断"的最大窗口。
    if (session->isAuthed() && session->token() == token)
    {
        const qint64 age = session->authAgeMs();
        if (age >= 0 && age < 60000)
        {
            if (uid != nullptr)
                *uid = session->uid();
            return true;
        }
    }

    // Redis token 缓存：跨连接/跨重启仍可命中；LOGOUT 时主动删除，吊销立即生效
    if (Cache::instance().usable())
    {
        QString cached;
        if (Cache::instance().get(QStringLiteral("vp:token:%1").arg(token), &cached))
        {
            const qint64 cachedUid = cached.toLongLong();
            if (session->isAuthed() && session->uid() != cachedUid)
            {
                replyError(session, frame.cmd, vp::ERR_TOKEN_INVALID,
                           QStringLiteral("连接身份与 token 不一致"));
                return false;
            }
            session->setAuth(cachedUid, token);
            if (uid != nullptr)
                *uid = cachedUid;
            return true;
        }
    }

    QSqlQuery query(Db::instance().database());
    query.prepare(QStringLiteral(
                      "SELECT uid, TIMESTAMPDIFF(SECOND, NOW(), expire_at) "
                      "FROM session_token WHERE token = ? AND expire_at > NOW()"));
    query.addBindValue(token);

    if (!query.exec())
    {
        qCritical("[auth] query failed: %s", qPrintable(query.lastError().text()));
        replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("会话查询失败"));
        return false;
    }

    if (!query.next())
    {
        replyError(session, frame.cmd, vp::ERR_TOKEN_INVALID, QStringLiteral("登录已过期"));
        return false;
    }

    const qint64 tokenUid = query.value(0).toLongLong();

    // 回填 Redis，TTL 与数据库里的过期时间对齐
    const int ttlSec = query.value(1).toInt();
    if (Cache::instance().usable() && ttlSec > 0)
    {
        Cache::instance().setEx(QStringLiteral("vp:token:%1").arg(token),
                                QString::number(tokenUid), ttlSec);
    }

    // 一条连接只能用一个身份：换号登录却复用旧连接时，必须重建会话
    if (session->isAuthed() && session->uid() != tokenUid)
    {
        replyError(session, frame.cmd, vp::ERR_TOKEN_INVALID, QStringLiteral("连接身份与 token 不一致"));
        return false;
    }

    session->setAuth(tokenUid, token);
    if (uid != nullptr)
        *uid = tokenUid;
    return true;
}
