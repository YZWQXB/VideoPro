#include "core/server.h"
#include "db/db.h"
#include "http/authhttp.h"
#include "http/livepushserver.h"
#include "service/cache.h"
#include "service/liveregistry.h"
#include "service/recordcleaner.h"
#include "service/transcoder.h"
#include "handler/uploadhandler.h"
#include "handler/videohandler.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QThreadPool>
#include <QTimer>
#include <QSettings>
#include <QJsonArray>
#include <QJsonObject>
#include <QSqlQuery>

/**
 * VideoPro 服务端入口
 *
 * 启动顺序：读配置 → 连 MySQL → 监听业务端口。
 * 任何一步失败都直接退出（返回非 0），不让服务带病运行——半死的服务比没起更难排查。
 *
 * 用法：./videopro [config.ini]
 */
int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("videopro"));
    app.setOrganizationName(QStringLiteral("MediaPro"));

    // 运维子命令：录制清理。放在配置解析之前，这样没配置也能先清磁盘。
    //   videopro --cleanup-records [--dry-run] [--json]
    // 目录/保留天数可用环境变量覆盖（测试与临时排查用）：
    //   VP_RECORD_DIR / VP_RECORD_KEEP_DAYS
    if (app.arguments().contains(QStringLiteral("--cleanup-records")))
    {
        const QStringList args = app.arguments();
        const bool dryRun = args.contains(QStringLiteral("--dry-run"));
        const bool asJson = args.contains(QStringLiteral("--json"));

        QString dir = qEnvironmentVariable("VP_RECORD_DIR");
        int keepDays = qEnvironmentVariable("VP_RECORD_KEEP_DAYS").toInt();

        if (dir.isEmpty() || keepDays <= 0)
        {
            // 没有环境变量时退回读配置（找不到配置就用默认值）
            QString ini;
            for (const QString &candidate : { QDir::current().filePath(QStringLiteral("config.ini")),
                                              QCoreApplication::applicationDirPath() + QStringLiteral("/config.ini") })
            {
                if (QFileInfo::exists(candidate)) { ini = candidate; break; }
            }
            if (!ini.isEmpty())
            {
                QSettings settings(ini, QSettings::IniFormat);
                if (dir.isEmpty())
                    dir = settings.value(QStringLiteral("record/path"), QStringLiteral("/var/media/live")).toString();
                if (keepDays <= 0)
                    keepDays = settings.value(QStringLiteral("record/keepDays"), 7).toInt();
            }
            if (dir.isEmpty())
                dir = QStringLiteral("/var/media/live");
            if (keepDays <= 0)
                keepDays = 7;
        }

        const RecordCleanResult r = cleanupRecordings(dir, keepDays, dryRun);
        if (asJson)
        {
            printf("{\"scanned\":%d,\"deleted\":%d,\"wouldDelete\":%d,\"kept\":%d,\"bytes\":%lld}\n",
                   r.scanned, dryRun ? 0 : r.deleted, dryRun ? r.deleted : 0, r.kept,
                   static_cast<long long>(r.bytes));
            fflush(stdout);
        }
        return 0;
    }

    // 配置文件查找顺序：
    //   1) 命令行第一个参数
    //   2) 当前工作目录
    //   3) 可执行文件目录
    //   4) 可执行文件目录往上最多 4 层（Qt Creator 的 build-xxx 目录就在源码目录下面）
    // 这样 IDE 里直接运行时不用手工把 config.ini 拷到构建目录。
    QStringList tried;
    QString iniPath;
    if (argc > 1)
    {
        iniPath = QString::fromLocal8Bit(argv[1]);
        tried << iniPath;
    }
    else
    {
        QStringList candidates;
        candidates << QDir::current().filePath(QStringLiteral("config.ini"));

        QString dir = QCoreApplication::applicationDirPath();
        candidates << dir + QStringLiteral("/config.ini");

        QDir walk(dir);
        for (int i = 0; i < 4; ++i)
        {
            if (!walk.cdUp())
                break;
            candidates << walk.filePath(QStringLiteral("config.ini"));
            // 同时看看源码目录那种 ../videopro/config.ini 的布局
            candidates << walk.filePath(QStringLiteral("videopro/config.ini"));
        }

        for (const QString &candidate : candidates)
        {
            tried << candidate;
            if (QFileInfo::exists(candidate))
            {
                iniPath = candidate;
                break;
            }
        }
    }

    if (iniPath.isEmpty())
    {
        qCritical("[main] 找不到 config.ini，已尝试:\n  %s",
                  qPrintable(tried.join(QStringLiteral("\n  "))));
        return 1;
    }

    QString error;
    if (!Db::instance().open(iniPath, &error))
    {
        qCritical("[main] %s", qPrintable(error));
        return 1;
    }

    // 阻塞 I/O（分片落盘、合并大文件、登录 pbkdf2）走线程池，别卡事件循环。
    // 4 核机器：主线程 1 + 线程池 3，够用又不至于把 CPU 吃满拖慢 ffmpeg。
    QThreadPool::globalInstance()->setMaxThreadCount(3);
    qInfo("[main] io thread pool = %d", QThreadPool::globalInstance()->maxThreadCount());

    // Redis 缓存：连不上只打警告、业务走 DB 降级，不能影响启动
    Cache::instance().init();

    // 端口支持环境变量覆盖：IDE 里调试时不必去停 systemd 的常驻服务，
    // 用 VP_PORT=9100 / VP_AUTH_PORT=8181 跑到另一组端口上即可。
    const QByteArray portEnv = qgetenv("VP_PORT");
    const int configuredPort = portEnv.isEmpty()
            ? Db::instance().configValue(QStringLiteral("server/port"), 9000).toInt()
            : portEnv.toInt();
    if (configuredPort <= 0 || configuredPort > 65535)
    {
        qCritical("[main] 非法端口配置: %d", configuredPort);
        return 1;
    }
    if (!portEnv.isEmpty())
        qInfo("[main] VP_PORT 覆盖端口: %d", configuredPort);

    Server server;
    if (!server.start(quint16(configuredPort)))
        return 1;

    // 推流鉴权回调：只给本机 nginx 用
    AuthHttp authHttp;
    const QByteArray authPortEnv = qgetenv("VP_AUTH_PORT");
    const int authPort = authPortEnv.isEmpty()
            ? Db::instance().configValue(QStringLiteral("server/authHttpPort"), 8081).toInt()
            : authPortEnv.toInt();
    if (!authHttp.start(quint16(authPort)))
        return 1;

    // 直播状态推送（WebSocket）：客户端连上就能收到房间快照与开播/下播事件，
    // 广场不必再每 5 秒轮询。
    LivePushServer livePush;
    QString publicBase = Db::instance()
            .configValue(QStringLiteral("media/publicBase"), QString())
            .toString();
    while (publicBase.endsWith(QLatin1Char('/')))
        publicBase.chop(1);
    livePush.setPublicBase(publicBase);

    // 快照里要带主播昵称，需要查库，所以在这里提供而不是放在 push 内部
    livePush.setSnapshotProvider([publicBase]() {
        QJsonArray items;
        QHash<qint64, QString> nicks;
        QSqlQuery nickQuery(Db::instance().database());
        if (nickQuery.exec(QStringLiteral("SELECT id, nick FROM user")))
        {
            while (nickQuery.next())
                nicks.insert(nickQuery.value(0).toLongLong(), nickQuery.value(1).toString());
        }

        const QJsonArray rooms = LiveRegistry::instance().snapshot();
        for (const QJsonValue &value : rooms)
        {
            const QJsonObject room = value.toObject();
            const QString name = room.value(QStringLiteral("name")).toString();
            const qint64 uid = static_cast<qint64>(room.value(QStringLiteral("uid")).toDouble());
            const QString nick = nicks.value(uid);
            QString title = room.value(QStringLiteral("title")).toString();
            if (title.isEmpty())
                title = nick.isEmpty() ? QStringLiteral("直播中")
                                       : QStringLiteral("%1的直播间").arg(nick);

            QJsonObject item;
            item.insert(QStringLiteral("name"), name);
            item.insert(QStringLiteral("uid"), static_cast<double>(uid));
            item.insert(QStringLiteral("title"), title);
            item.insert(QStringLiteral("author"), nick.isEmpty() ? QStringLiteral("主播") : nick);
            item.insert(QStringLiteral("viewers"), room.value(QStringLiteral("viewers")).toInt());
            item.insert(QStringLiteral("status"), QStringLiteral("live"));
            item.insert(QStringLiteral("hlsUrl"),
                        publicBase + QStringLiteral("/live-hls/") + name + QStringLiteral(".m3u8"));
            items.append(item);
        }
        return items;
    });

    const QByteArray pushPortEnv = qgetenv("VP_PUSH_PORT");
    const int pushPort = pushPortEnv.isEmpty()
            ? Db::instance().configValue(QStringLiteral("server/pushPort"), 8082).toInt()
            : pushPortEnv.toInt();
    if (!livePush.start(quint16(pushPort)))
        return 1;

    QObject::connect(&LiveRegistry::instance(), &LiveRegistry::roomStarted,
            &livePush, &LivePushServer::onRoomStarted);
    QObject::connect(&LiveRegistry::instance(), &LiveRegistry::roomStopped,
            &livePush, &LivePushServer::onRoomStopped);
    QObject::connect(&LiveRegistry::instance(), &LiveRegistry::viewersChanged,
            &livePush, &LivePushServer::onViewersChanged);

    // 上次进程退出时可能还有 status=0 的视频，重新排进转码队列
    Transcoder::instance().resumePending();

    // 录制文件定时清理：默认每小时一次、保留 7 天（config.ini 的 [record] 段可改）
    {
        const QString recordDir = Db::instance()
                .configValue(QStringLiteral("record/path"), QStringLiteral("/var/media/live")).toString();
        const int keepDays = Db::instance()
                .configValue(QStringLiteral("record/keepDays"), 7).toInt();
        const int everyHours = qMax(1, Db::instance()
                .configValue(QStringLiteral("record/cleanEveryHours"), 1).toInt());

        auto *cleaner = new QTimer(&app);
        cleaner->setInterval(everyHours * 3600 * 1000);
        QObject::connect(cleaner, &QTimer::timeout, &app, [recordDir, keepDays]() {
            cleanupRecordings(recordDir, keepDays, false);
        });
        cleaner->start();

        // 启动时先扫一次：避免服务停了几天后磁盘已经满
        QTimer::singleShot(5000, &app, [recordDir, keepDays]() {
            cleanupRecordings(recordDir, keepDays, false);
        });
        qInfo("[record] auto cleanup every %dh, keep %d days, dir=%s",
              everyHours, keepDays, qPrintable(recordDir));
    }

    // 观看数：播放上报只累加 Redis 计数，定时批量回写 MySQL
    {
        const int flushSeconds = qMax(5, Db::instance()
                .configValue(QStringLiteral("cache/flushSeconds"), 60).toInt());
        auto *flushTimer = new QTimer(&app);
        flushTimer->setInterval(flushSeconds * 1000);
        QObject::connect(flushTimer, &QTimer::timeout, &app, &videohandler::flushViewCounts);
        flushTimer->start();
        QObject::connect(&app, &QCoreApplication::aboutToQuit, &app, &videohandler::flushViewCounts);
        qInfo("[cache] view counter flush every %ds", flushSeconds);
    }

    // 上传进度：内存里累计的分片数每 200ms 批量写一次 upload_task
    {
        auto *uploadFlush = new QTimer(&app);
        uploadFlush->setInterval(200);
        QObject::connect(uploadFlush, &QTimer::timeout, &app, &uploadhandler::flushUploadStates);
        uploadFlush->start();
    }

    qInfo("[main] videopro server ready (config=%s)", qPrintable(iniPath));
    return app.exec();
}
