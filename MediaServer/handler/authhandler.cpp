#include "authhandler.h"
#include "urlhelper.h"

#include "../core/clientsession.h"

#include "../core/router.h"
#include "../db/db.h"
#include "../service/cache.h"
#include "../service/crypto.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QPointer>
#include <QThreadPool>
#include <QTimer>

#include <functional>
#include <memory>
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

/// 把阻塞计算丢到线程池（登录的 pbkdf2 哈希），避免卡住单线程事件循环
class HashTask : public QRunnable
{
public:
    explicit HashTask(std::function<void()> fn) : m_fn(std::move(fn)) {}
    void run() override { m_fn(); }

private:
    std::function<void()> m_fn;
};

constexpr int kLoginFailMax = 10;        // 同一手机号 5 分钟内最多失败 10 次
constexpr int kLoginFailWindowSec = 300;

/// 登录工作线程回传的结果（token/推流凭据都在工作线程里建好，主线程只负责回包）
struct LoginOutcome
{
    bool pass = false;
    bool internalError = false;
    QString token;
    QString stream;
    QString pushToken;
    QString pushUrl;
    QString pushExpireAt;
};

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

    // 登录失败限流：同一手机号 5 分钟内失败 10 次后直接拒绝，避免 pbkdf2 被刷
    // （Redis 不可用时跳过，不影响正常登录）
    const QString failKey = QStringLiteral("vp:lfb:%1").arg(phone);
    if (Cache::instance().usable())
    {
        QString fails;
        if (Cache::instance().get(failKey, &fails) && fails.toInt() >= kLoginFailMax)
        {
            router::replyError(session, frame.cmd, vp::ERR_BAD_CREDENTIAL,
                               QStringLiteral("登录尝试过于频繁，请稍后再试"));
            return;
        }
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

    // pbkdf2 是故意慢的（几十毫秒级），而且密码通过后要写 session_token + push_ticket
    // 两条记录（各自一个事务提交，在这台磁盘上几十毫秒）。整条链路都丢到线程池，
    // 主线程只做回包：否则高并发登录时列表/心跳全被写事务堵在后面。
    // 配置项按首次登录时读一次（改配置需重启，与 mediaRoot 一致）。
    static const int pushMinutes = qMax(1, Db::instance()
            .configValue(QStringLiteral("live/pushTicketMinutes"), 10).toInt());
    static const bool pushTls = Db::instance()
            .configValue(QStringLiteral("rtmp/pushTls"), 0).toInt() != 0;
    static const int pushPort = Db::instance()
            .configValue(QStringLiteral("rtmp/pushPort"), pushTls ? 1936 : 1935).toInt();
    static const QString pushPrefix = []() {
        QString host = publicBase();
        host.remove(QRegularExpression(QStringLiteral("^https?://")));
        host = host.section(QLatin1Char('/'), 0, 0).section(QLatin1Char(':'), 0, 0);
        return QStringLiteral("%1://%2:%3/live/")
                .arg(pushTls ? QStringLiteral("rtmps") : QStringLiteral("rtmp"), host)
                .arg(pushPort);
    }();

    const QPointer<ClientSession> guard(session);
    const auto outcome = std::make_shared<LoginOutcome>();
    QThreadPool::globalInstance()->start(new HashTask([=]() {
        outcome->pass = crypto::safeEquals(crypto::pbkdf2Hex(authKey, salt), storedHash);
        if (outcome->pass)
        {
            QSqlDatabase db = Db::instance().workerDatabase();
            if (!db.isOpen())
            {
                outcome->internalError = true;
            }
            else
            {
                // 不用 QUuid::WithoutBraces（Qt 5.11+ 才有），手动去括号
                QString token = QUuid::createUuid().toString();
                token.remove(QLatin1Char('{'));
                token.remove(QLatin1Char('}'));

                QSqlQuery ins(db);
                ins.prepare(QStringLiteral(
                                "INSERT INTO session_token (token, uid, expire_at) "
                                "VALUES (?, ?, NOW() + INTERVAL 7 DAY)"));
                ins.addBindValue(token);
                ins.addBindValue(uid);
                if (!ins.exec())
                {
                    qCritical("[auth] insert token failed: %s", qPrintable(ins.lastError().text()));
                    outcome->internalError = true;
                }
                else
                {
                    outcome->token = token;

                    // 一次性推流凭据（原 issuePushTicket 的入库部分）
                    const QString stream = QStringLiteral("u%1_%2").arg(uid).arg(crypto::randomHex(8));
                    const QString pushToken = crypto::randomHex(16);
                    QSqlQuery tk(db);
                    tk.prepare(QStringLiteral(
                                   "INSERT INTO push_ticket (uid, stream_name, push_token, expire_at) "
                                   "VALUES (?, ?, ?, NOW() + INTERVAL ? MINUTE)"));
                    tk.addBindValue(uid);
                    tk.addBindValue(stream);
                    tk.addBindValue(pushToken);
                    tk.addBindValue(pushMinutes);
                    if (tk.exec())
                    {
                        outcome->stream = stream;
                        outcome->pushToken = pushToken;
                        outcome->pushExpireAt = QDateTime::currentDateTime()
                                .addSecs(pushMinutes * 60)
                                .toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
                        outcome->pushUrl = pushPrefix + stream + QStringLiteral("__") + pushToken;
                    }
                    else
                    {
                        // 推流凭据失败不阻塞登录（与原来一致：登录成功但没有开播凭据字段）
                        qCritical("[push] issue ticket failed: %s", qPrintable(tk.lastError().text()));
                    }
                }
            }
        }

        QTimer::singleShot(0, qApp, [=]() {
            ClientSession *sess = guard.data();
            if (sess == nullptr)
                return;                             // 连接已断开

            if (!outcome->pass)
            {
                if (Cache::instance().usable())
                {
                    qint64 failed = 0;
                    if (Cache::instance().incr(failKey, &failed) && failed == 1)
                        Cache::instance().expire(failKey, kLoginFailWindowSec);
                }
                router::replyError(sess, frame.cmd, vp::ERR_BAD_CREDENTIAL,
                                   QStringLiteral("账号或密码错误"));
                return;
            }
            if (outcome->internalError)
            {
                router::replyError(sess, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("会话创建失败"));
                return;
            }
            if (Cache::instance().usable())
                Cache::instance().del(failKey);

            sess->setAuth(uid, outcome->token);
            // token 写进 Redis，后续请求的鉴权先查这个（与库里的 7 天有效期对齐）
            Cache::instance().setEx(QStringLiteral("vp:token:%1").arg(outcome->token),
                                    QString::number(uid), 7 * 86400);

            QJsonObject out;
            out.insert(QStringLiteral("token"), outcome->token);
            out.insert(QStringLiteral("uid"), static_cast<double>(uid));
            out.insert(QStringLiteral("nick"), nick);
            out.insert(QStringLiteral("expireDays"), 7);
            if (!outcome->stream.isEmpty())
            {
                out.insert(QStringLiteral("pushStream"), outcome->stream);
                out.insert(QStringLiteral("pushToken"), outcome->pushToken);
                out.insert(QStringLiteral("pushExpireAt"), outcome->pushExpireAt);
                out.insert(QStringLiteral("pushUrl"), outcome->pushUrl);
            }

            qInfo("[auth] login ok uid=%lld", static_cast<long long>(uid));
            router::reply(sess, frame.cmd, out);
        });
    }));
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

    // 服务端 token 吊销后同步删缓存，避免"已登出还能用旧 token"
    Cache::instance().del(QStringLiteral("vp:token:%1").arg(token));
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
