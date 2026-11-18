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
