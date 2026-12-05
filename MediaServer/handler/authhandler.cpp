#include "authhandler.h"

#include "../core/clientsession.h"

#include "../core/router.h"
#include "../db/db.h"
#include "../service/crypto.h"

#include <QDateTime>
#include <QDebug>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>

namespace {

QJsonObject bodyOf(const vp::Frame &frame)
{
    return QJsonDocument::fromJson(frame.body).object();
}

bool isValidPhone(const QString &phone)
{
    static const QRegularExpression re(QStringLiteral("^1[3-9]\\d{9}$"));
    return re.match(phone).hasMatch();
}

/// authKey = SHA-256 的 hex，长度固定 64
bool isValidAuthKey(const QString &key)
{
    static const QRegularExpression re(QStringLiteral("^[0-9a-fA-F]{64}$"));
    return re.match(key).hasMatch();
}

QString defaultNick(const QString &phone)
{
    return QStringLiteral("用户%1").arg(phone.right(4));
}

bool execOrFail(QSqlQuery &query, const vp::Frame &frame, ClientSession *session,
                const char *what)
{
    if (query.exec())
        return true;
    qCritical("[auth] %s failed: %s", what, qPrintable(query.lastError().text()));
    router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("服务端内部错误"));
    return false;
}

} // namespace


namespace {

/// 生成一张一次性推流凭证：随机流名 + 随机 token + 短期有效期
/// 库里只存流名与 token 的绑定关系，on_publish 回调据此校验
QJsonObject issuePushTicket(qint64 uid)
{
    const QString stream = QStringLiteral("u%1_%2").arg(uid).arg(crypto::randomHex(8));
    const QString pushToken = crypto::randomHex(16);
    const int minutes = Db::instance()
            .configValue(QStringLiteral("live/pushTicketMinutes"), 10).toInt();

    QString publicBase = Db::instance()
            .configValue(QStringLiteral("media/publicBase"), QString()).toString();
    while (publicBase.endsWith(QLatin1Char('/')))
        publicBase.chop(1);
    // https://host  ->  host；推流固定走 RTMPS 1936
    QString host = publicBase;
    host.remove(QRegularExpression(QStringLiteral("^https?://")));
    host = host.section(QLatin1Char('/'), 0, 0).section(QLatin1Char(':'), 0, 0);

    QSqlQuery insert(Db::instance().database());
    insert.prepare(QStringLiteral(
                       "INSERT INTO push_ticket (uid, stream_name, push_token, expire_at) "
                       "VALUES (?, ?, ?, NOW() + INTERVAL ? MINUTE)"));
    insert.addBindValue(uid);
    insert.addBindValue(stream);
    insert.addBindValue(pushToken);
    insert.addBindValue(minutes);

    QJsonObject out;
    if (!insert.exec())
    {
        qCritical("[push] issue ticket failed: %s", qPrintable(insert.lastError().text()));
        out.insert(QStringLiteral("code"), int(vp::ERR_INTERNAL));
        out.insert(QStringLiteral("message"), QStringLiteral("生成推流凭证失败"));
        return out;
    }

    out.insert(QStringLiteral("pushStream"), stream);
    out.insert(QStringLiteral("pushToken"), pushToken);
    out.insert(QStringLiteral("pushExpireAt"),
               QDateTime::currentDateTime().addSecs(minutes * 60)
                       .toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
    // 为什么把 token 塞进流名而不是 ?token=：
    // 本机 nginx-rtmp 不回传客户端的 args，回调里拿不到 query，
    // 嵌进流名（<stream>__<token>）任何 nginx 版本都能稳定解析。
    // 推流入口可配置：rtmp/pushTls=1 走 RTMPS(1936，stunnel 终结 TLS)，
    // 默认 0 走明文 RTMP(1935)。鉴权仍由流名里的 token 完成。
    // 实测 stunnel 转发 RTMPS 时吞吐被卡在小几十 KB，直播会停在那不动，
    // 所以默认用明文；需要加密时把 pushTls 改回 1 并确认 stunnel 链路。
    const bool pushTls = Db::instance()
            .configValue(QStringLiteral("rtmp/pushTls"), 0).toInt() != 0;
    const QString pushScheme = pushTls ? QStringLiteral("rtmps") : QStringLiteral("rtmp");
    const int pushPort = Db::instance()
            .configValue(QStringLiteral("rtmp/pushPort"), pushTls ? 1936 : 1935).toInt();

    out.insert(QStringLiteral("pushUrl"),
               QStringLiteral("%1://%2:%3/live/%4__%5")
               .arg(pushScheme, host).arg(pushPort).arg(stream, pushToken));
    return out;
}

} // namespace

void authhandler::handleRegister(const vp::Frame &frame, ClientSession *session)
{
    const QJsonObject body = bodyOf(frame);
    const QString phone = body.value(QStringLiteral("phone")).toString().trimmed();
    const QString authKey = body.value(QStringLiteral("authKey")).toString();
    const QString nick = body.value(QStringLiteral("nick")).toString().trimmed();

    if (!isValidPhone(phone))
    {
        router::replyError(session, frame.cmd, vp::ERR_BAD_PARAM, QStringLiteral("手机号格式不正确"));
        return;
    }
    if (!isValidAuthKey(authKey))
    {
        router::replyError(session, frame.cmd, vp::ERR_BAD_PARAM, QStringLiteral("口令摘要格式不正确"));
        return;
    }
    // 用户自定义 ID：长度卡在 2-16，且不允许和别人重名（登录后展示、卡片作者都用它）
    if (!nick.isEmpty())
    {
        if (nick.size() < 2 || nick.size() > 16)
        {
            router::replyError(session, frame.cmd, vp::ERR_BAD_PARAM,
                               QStringLiteral("用户名需 2-16 个字符"));
            return;
        }
        QSqlQuery exists(Db::instance().database());
        exists.prepare(QStringLiteral("SELECT 1 FROM user WHERE nick = ? LIMIT 1"));
        exists.addBindValue(nick);
        if (exists.exec() && exists.next())
        {
            router::replyError(session, frame.cmd, vp::ERR_BAD_PARAM,
                               QStringLiteral("该用户名已被占用，换一个试试"));
            return;
        }
    }

    const QString salt = crypto::randomHex(16);
    const QString hash = crypto::pbkdf2Hex(authKey, salt);

    QSqlQuery query(Db::instance().database());
    query.prepare(QStringLiteral(
                      "INSERT INTO user (phone, pwd_hash, pwd_salt, nick) VALUES (?, ?, ?, ?)"));
    query.addBindValue(phone);
    query.addBindValue(hash);
    query.addBindValue(salt);
    query.addBindValue(nick.isEmpty() ? defaultNick(phone) : nick.left(32));

    if (!query.exec())
    {
        // 1062 = Duplicate entry，靠唯一索引兜住并发注册，而不是先查后插
        if (query.lastError().nativeErrorCode() == QStringLiteral("1062"))
        {
            router::replyError(session, frame.cmd, vp::ERR_PHONE_TAKEN,
                               QStringLiteral("该手机号已注册"));
            return;
        }
        qCritical("[auth] insert user failed: %s", qPrintable(query.lastError().text()));
        router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("注册失败，请稍后重试"));
        return;
    }

    const qint64 newUid = query.lastInsertId().toLongLong();

    QJsonObject out;
    out.insert(QStringLiteral("uid"), static_cast<double>(newUid));
    qInfo("[auth] register ok phone=%s uid=%lld",
          qPrintable(phone), static_cast<long long>(newUid));
    router::reply(session, frame.cmd, out);
}

void authhandler::handleLogin(const vp::Frame &frame, ClientSession *session)
{
    const QJsonObject body = bodyOf(frame);
    const QString phone = body.value(QStringLiteral("phone")).toString().trimmed();
    const QString authKey = body.value(QStringLiteral("authKey")).toString();

    if (!isValidPhone(phone) || !isValidAuthKey(authKey))
    {
        router::replyError(session, frame.cmd, vp::ERR_BAD_PARAM, QStringLiteral("参数格式不正确"));
        return;
    }

    QSqlQuery query(Db::instance().database());
    query.prepare(QStringLiteral(
                      "SELECT id, nick, pwd_hash, pwd_salt FROM user WHERE phone = ?"));
    query.addBindValue(phone);

    if (!execOrFail(query, frame, session, "select user"))
        return;

    if (!query.next())
    {
        // 不区分"账号不存在"和"密码错误"，避免被用来枚举手机号
        router::replyError(session, frame.cmd, vp::ERR_BAD_CREDENTIAL,
                           QStringLiteral("账号或密码错误"));
        return;
    }

    const qint64 uid = query.value(0).toLongLong();
    const QString nick = query.value(1).toString();
    const QString storedHash = query.value(2).toString();
    const QString salt = query.value(3).toString();

    if (!crypto::safeEquals(crypto::pbkdf2Hex(authKey, salt), storedHash))
    {
        router::replyError(session, frame.cmd, vp::ERR_BAD_CREDENTIAL,
                           QStringLiteral("账号或密码错误"));
        return;
    }

    // 不用 QUuid::WithoutBraces（Qt 5.11+ 才有），手动去括号，兼容更老的 Qt
    QString token = QUuid::createUuid().toString();
    token.remove(QLatin1Char('{'));
    token.remove(QLatin1Char('}'));

    QSqlQuery insert(Db::instance().database());
    insert.prepare(QStringLiteral(
                       "INSERT INTO session_token (token, uid, expire_at) "
                       "VALUES (?, ?, NOW() + INTERVAL 7 DAY)"));
    insert.addBindValue(token);
    insert.addBindValue(uid);

    if (!execOrFail(insert, frame, session, "insert token"))
        return;

    session->setAuth(uid, token);

    QJsonObject out;
    out.insert(QStringLiteral("token"), token);
    out.insert(QStringLiteral("uid"), static_cast<double>(uid));
    out.insert(QStringLiteral("nick"), nick);
    out.insert(QStringLiteral("expireDays"), 7);

    // 一次性推流凭证：客户端开播前直接用它拼 rtmps 地址，不再硬编码密钥
    const QJsonObject ticket = issuePushTicket(uid);
    for (auto it = ticket.constBegin(); it != ticket.constEnd(); ++it)
    {
        if (it.key() != QLatin1String("code") && it.key() != QLatin1String("message"))
            out.insert(it.key(), it.value());
    }

    qInfo("[auth] login ok uid=%lld", static_cast<long long>(uid));
    router::reply(session, frame.cmd, out);
}

void authhandler::handleLogout(const vp::Frame &frame, ClientSession *session)
{
    const QString token = router::tokenOf(frame);
    if (token.isEmpty())
    {
        router::replyError(session, frame.cmd, vp::ERR_TOKEN_INVALID, QStringLiteral("缺少 token"));
        return;
    }

    QSqlQuery query(Db::instance().database());
    query.prepare(QStringLiteral("DELETE FROM session_token WHERE token = ?"));
    query.addBindValue(token);

    if (!execOrFail(query, frame, session, "delete token"))
        return;

    session->clearAuth();
    router::reply(session, frame.cmd, QJsonObject());
}

void authhandler::handleHeartbeat(const vp::Frame &frame, ClientSession *session)
{
    // 心跳同时承担"验活"：token 过期就没必要维持这条连接
    qint64 uid = 0;
    if (!router::requireAuth(frame, session, &uid))
        return;

    QJsonObject out;
    out.insert(QStringLiteral("uid"), static_cast<double>(uid));
    out.insert(QStringLiteral("serverTime"),
               QString::number(QDateTime::currentSecsSinceEpoch()));
    router::reply(session, frame.cmd, out);
}

void authhandler::handlePushTicket(const vp::Frame &frame, ClientSession *session)
{
    qint64 uid = 0;
    if (!router::requireAuth(frame, session, &uid))
        return;

    const QJsonObject ticket = issuePushTicket(uid);
    const int code = ticket.value(QStringLiteral("code")).toInt(0);
    if (code != 0)
    {
        router::replyError(session, frame.cmd, vp::ErrorCode(code),
                           ticket.value(QStringLiteral("message")).toString());
        return;
    }

    QJsonObject out = ticket;
    router::reply(session, frame.cmd, out);
}
