#include "core/server.h"
#include "db/db.h"
#include "http/authhttp.h"
#include "service/transcoder.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFileInfo>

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

    // 上次进程退出时可能还有 status=0 的视频，重新排进转码队列
    Transcoder::instance().resumePending();

    qInfo("[main] videopro server ready (config=%s)", qPrintable(iniPath));
    return app.exec();
}
