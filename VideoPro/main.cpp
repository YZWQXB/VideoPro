#include "dialog.h"
#include "loadlogin.h"
#include "ui/previewplayer.h"
#include "net/netclient.h"
#include "net/livepushclient.h"
#include "videomenu.h"
#include "live/camerawindow.h"
#include "live/livewindow.h"

#include <QApplication>
#include <QFile>
#include <QLineEdit>
#include <QNetworkProxyFactory>
#include <QPushButton>
#include <QSettings>
#include <QStringList>
#include <QPointer>
#include <QCheckBox>
#include <QTimer>
#include <QThread>
#include <QElapsedTimer>
#include <QLabel>
#include <QListView>
#include <QMenu>
#include <QAction>
#include <QMouseEvent>

#include <iostream>
using namespace  std;

extern "C"
{
 #include "libavcodec/avcodec.h"
 #include "libavformat/avformat.h"
 #include "libavutil/pixfmt.h"
 #include "libswscale/swscale.h"
 #include "libavformat/avformat.h"
 #include "libavdevice/avdevice.h"
 #include"libswresample/swresample.h"
 #include"libavutil/time.h"
 #include "SDL.h"
}

/**
 * 启动流程：
 *   登录 / 注册（请求 VM 上的 videopro 服务端）→ 成功后才进主界面（VideoMenu）
 * 原播放器窗口（dialog.h）未改动，随时可退回旧流程。
 *
 * 调试开关（--server 会被单独摘出来，可与其它参数任意组合）：
 *   --server <host:port>   覆盖服务端地址，优先于 QSettings 里的值
 *   --menu                 跳过登录直接进主界面
 *   --live                 直接打开直播工作室
 *   --shot <png> [page]    主界面渲染成图片后退出
 *   --shot-live <png>      直播工作室渲染成图片后退出
 *   --shot-login <png>     登录页截图
 *   --shot-register <png>  注册页截图
 */
#undef main
/// Windows 的 GUI 子系统程序里 qInfo 默认走 OutputDebugString，终端看不到；
/// 统一转到 stderr，便于 --live-watch / --seek-test 这类验收看日志
static void vpMessageHandler(QtMsgType, const QMessageLogContext &, const QString &msg)
{
    fprintf(stderr, "%s\n", qPrintable(msg));
    fflush(stderr);
}

int main(int argc, char *argv[])
{
    // 高 DPI 缩放需在 QApplication 构造前设置，否则 125%/150% 缩放下布局会挤
    QApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
    QApplication a(argc, argv);
    qInstallMessageHandler(vpMessageHandler);

    // 服务端在局域网/本机，不能走系统代理：开着 Clash 一类工具时，
    // Qt 会把 192.168.x 的 TCP 也交给代理，表现成 "proxy type is invalid"
    QNetworkProxyFactory::setUseSystemConfiguration(false);

    // 全局样式：所有配色/圆角/状态样式集中在 resources/style.qss
    QFile qss(QStringLiteral(":/style.qss"));
    if (qss.open(QIODevice::ReadOnly | QIODevice::Text))
    {
        a.setStyleSheet(QString::fromUtf8(qss.readAll()));
        qss.close();
    }

    // ---- 参数解析：先把 --server 摘出来，剩下的位置参数保持原有含义 ----
    QStringList args;
    QString serverOverride;
    for (int i = 1; i < argc; ++i)
    {
        const QString arg = QString::fromLocal8Bit(argv[i]);
        if (arg == QStringLiteral("--server") && i + 1 < argc)
        {
            serverOverride = QString::fromLocal8Bit(argv[++i]);
            continue;
        }
        args.append(arg);
    }

    const QString arg1 = args.value(0);
    const QString arg2 = args.value(1);
    const QString arg3 = args.value(2);

    // ---- 服务端地址：命令行 > QSettings > 127.0.0.1:9000 ----
    QSettings settings(QStringLiteral("VideoPro"), QStringLiteral("client"));
    QString host = settings.value(QStringLiteral("server/host"),
                                  QStringLiteral("127.0.0.1")).toString();
    quint16 port = quint16(settings.value(QStringLiteral("server/port"), 9000).toInt());

    if (!serverOverride.isEmpty())
    {
        const int colon = serverOverride.lastIndexOf(QLatin1Char(':'));
        if (colon > 0)
        {
            host = serverOverride.left(colon);
            port = quint16(serverOverride.mid(colon + 1).toInt());
        }
        // --server 指定后持久化，避免下次裸启动（双击/IDE Run）回退到默认地址连不上
        settings.setValue(QStringLiteral("server/host"), host);
        settings.setValue(QStringLiteral("server/port"), int(port));
        settings.sync();
    }
    NetClient::instance()->setEndpoint(host, port);
    qInfo("[main] server endpoint = %s", qPrintable(NetClient::instance()->endpointText()));

    //这里简单的输出一个版本号
    cout << "Hello FFmpeg!" << endl;
    av_register_all();
    unsigned version = avcodec_version();
    cout << "version is:" << version<<endl;

    const bool shotLogin = (arg1 == QStringLiteral("--shot-login"));
    const bool shotRegister = (arg1 == QStringLiteral("--shot-register"));
    const bool shotLive = (arg1 == QStringLiteral("--shot-live"));
    const bool previewMenu = (arg1 == QStringLiteral("--menu")
                              || arg1 == QStringLiteral("--shot")
                              || arg1 == QStringLiteral("--play")
                              || arg1 == QStringLiteral("--seek-test")
                              || arg1 == QStringLiteral("--upload")
                              || arg1 == QStringLiteral("--scan")
                              || arg1 == QStringLiteral("--hover")
                              || arg1 == QStringLiteral("--failures")
                              || arg1 == QStringLiteral("--tv-play")
                              || arg1 == QStringLiteral("--category")
                              || arg1 == QStringLiteral("--push")
                              || arg1 == QStringLiteral("--live-watch")
                              || arg1 == QStringLiteral("--go-live")
                              || arg1 == QStringLiteral("--ws-auth-fail")
                              || arg1 == QStringLiteral("--play-close")
                              || arg1 == QStringLiteral("--try-login")
                              || arg1 == QStringLiteral("--live")
                              || arg1 == QStringLiteral("--live-states")
                              || arg1 == QStringLiteral("--push-long")
                              || arg1 == QStringLiteral("--ui-check")
                              || arg1 == QStringLiteral("--logout-check")
                              || arg1 == QStringLiteral("--preview-abort")
                              || arg1 == QStringLiteral("--preview-cycle")
                              || arg1 == QStringLiteral("--play-multi")
                              || arg1 == QStringLiteral("--play-cycle"));

    if (shotLogin || shotRegister)
    {
        loadlogin login;
        login.showPage(shotRegister ? 1 : 0);
        login.show();
        QTimer::singleShot(600, [&login, arg2]() {
            if (!arg2.isEmpty())
                login.grab().save(arg2);
            qApp->quit();
        });
        return a.exec();
    }

    if (shotLive || arg1 == QStringLiteral("--live"))
    {
        LiveWindow live;
        live.setStreamUrl(QStringLiteral("rtmp://%1:1935/live/videopro").arg(host));
        live.show();
        if (shotLive)
        {
            QTimer::singleShot(2000, [&live, arg2]() {
                if (!arg2.isEmpty())
                    live.grab().save(arg2);
                qApp->quit();
            });
        }
        return a.exec();
    }

    // 调试用：--try-login <phone> <pwd> 自动填表并点登录，按结果返回码退出
    // 0 = 登录成功；2 = 失败或超时。用于在没有人工干预的情况下验证整条链路。
    if (arg1 == QStringLiteral("--try-login"))
    {
        loadlogin login;
        if (auto *acc = login.findChild<QLineEdit *>(QStringLiteral("le_account")))
            acc->setText(arg2);
        if (auto *pwd = login.findChild<QLineEdit *>(QStringLiteral("le_password")))
            pwd->setText(arg3);

        login.show();
        QTimer::singleShot(400, &login, [&login]() {
            if (auto *btn = login.findChild<QPushButton *>(QStringLiteral("pb_login")))
                btn->click();
        });

        // 第 4 个位置参数可选：失败后把窗口连同提示一起截下来
        const QString shotPath = args.value(3);
        QTimer::singleShot(1800, &login, [&login, shotPath]() {
            if (!shotPath.isEmpty() && login.isVisible())
                login.grab().save(shotPath);
            qApp->quit();
        });

        a.exec();

        const bool ok = NetClient::instance()->isLoggedIn();
        qInfo("[test] login result = %s", ok ? "accepted" : "rejected");
        if (!ok)
            return 2;

        // 第 5 个位置参数可选：登录成功后进主界面、停在设置页并截图（核对账号状态）
        const QString menuShot = args.value(4);
        if (!menuShot.isEmpty())
        {
            VideoMenu menu;
            menu.showPage(7);   // 设置页（删除短视频后索引前移）
            menu.show();
            QTimer::singleShot(900, [&menu, menuShot]() {
                menu.grab().save(menuShot);
                qApp->quit();
            });
            return a.exec();
        }
        return 0;
    }

    // 调试用：--seek-test <url> [秒数个逗号列表] 依次做多次跳转，打印每次耗时
    if (arg1 == QStringLiteral("--seek-test"))
    {
        auto *dialog = new Dialog();
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->playMedia(arg2, QStringLiteral("跳转测试"));
        dialog->show();

        QStringList plan = arg3.split(QLatin1Char(','), QString::SkipEmptyParts);
        if (plan.isEmpty())
            plan << QStringLiteral("15") << QStringLiteral("4");

        int delay = 3000;
        for (const QString &sec : plan)
        {
            const int target = sec.trimmed().toInt();
            QTimer::singleShot(delay, dialog, [dialog, target]() { dialog->debugSeekTo(target); });
            delay += 1500;      // 每次跳转留 1.5s，够看完"首帧"日志
        }
        QTimer::singleShot(delay + 1500, []() { qApp->quit(); });
        return a.exec();
    }

    if (!previewMenu)
    {
        loadlogin login;
        if (login.exec() != QDialog::Accepted)
            return 0;   // 用户关闭了登录框，或登录失败后主动退出
    }

    // 调试用：--go-live <png> 走真实开播链路（换凭证 → 开工作室 → 点开始推流）
    // 调试用：--ui-check <前缀> 验证"直播广场右上角按钮""侧栏开播""开播后摄像头默认关闭"
    if (arg1 == QStringLiteral("--ui-check"))
    {
        NetClient::instance()->login(QStringLiteral("13900000001"), QStringLiteral("123456"));
        auto *menu = new VideoMenu;
        menu->show();

        const QString prefix = arg2;

        QTimer::singleShot(1200, menu, [menu]() { menu->showPage(1); });
        QTimer::singleShot(2200, menu, [menu, prefix]() {
            if (auto *btn = menu->findChild<QPushButton *>(QStringLiteral("pb_goLive")))
            {
                qInfo("[ui-check] 我要开播按钮: text=%s role=%s visible=%d",
                      qPrintable(btn->text()),
                      qPrintable(btn->property("role").toString()),
                      int(btn->isVisible()));
            }
            menu->grab().save(prefix + QStringLiteral("_plaza.png"));
        });
        QTimer::singleShot(2600, menu, [menu]() {
            if (auto *btn = menu->findChild<QPushButton *>(QStringLiteral("pb_goLive")))
                btn->click();
        });
        QTimer::singleShot(4200, menu, [prefix]() {
            for (QWidget *w : QApplication::topLevelWidgets())
            {
                if (!w->isVisible() || w->findChild<QPushButton *>(QStringLiteral("pb_start")) == nullptr)
                    continue;
                if (auto *cam = w->findChild<QCheckBox *>(QStringLiteral("cb_camera")))
                    qInfo("[ui-check] 摄像头默认勾选=%d", int(cam->isChecked()));
                w->grab().save(prefix + QStringLiteral("_studio.png"));
            }
        });
        QTimer::singleShot(5200, []() { qApp->quit(); });
        return a.exec();
    }

    // 调试用：--logout-check <前缀> 验证"点头像→菜单→退出登录→主界面关闭→弹登录页"
    if (arg1 == QStringLiteral("--logout-check"))
    {
        NetClient::instance()->login(QStringLiteral("13900000001"), QStringLiteral("123456"));
        auto *menu = new VideoMenu;
        QObject::connect(menu, &VideoMenu::SIG_logoutRequested, menu, [menu]() {
            qInfo("[logout] SIG_logoutRequested -> close main window");
            menu->close();          // 与 main 的 lambda 行为一致
        });
        menu->show();
        const QString prefix = arg2;

        auto report = [menu](const char *tag) {
            auto *lbUser = menu->findChild<QLabel *>(QStringLiteral("lb_user"));
            auto *leUrl  = menu->findChild<QLineEdit *>(QStringLiteral("le_rtmpUrl"));
            qInfo("[logout] %s loggedIn=%d uid=%lld user=%s pushUrl=%s",
                  tag, int(NetClient::instance()->isLoggedIn()),
                  static_cast<long long>(NetClient::instance()->user().uid),
                  qPrintable(lbUser ? lbUser->text() : QString()),
                  qPrintable(leUrl ? leUrl->text() : QString()));
        };

        QTimer::singleShot(1500, menu, [menu, report]() {
            report("before");
            auto *avatar = menu->findChild<QLabel *>(QStringLiteral("lb_avatar"));
            if (avatar == nullptr)
                return;
            QMouseEvent press(QEvent::MouseButtonPress, QPointF(avatar->rect().center()),
                              Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QMouseEvent release(QEvent::MouseButtonRelease, QPointF(avatar->rect().center()),
                                Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
            QCoreApplication::sendEvent(avatar, &press);
            QCoreApplication::sendEvent(avatar, &release);
        });
        QTimer::singleShot(1900, menu, [menu, prefix]() {
            auto *m = menu->findChild<QMenu *>(QStringLiteral("avatarMenu"));
            if (m == nullptr)
                return;
            QStringList texts;
            for (QAction *a : m->actions())
                texts << (a->isSeparator() ? QStringLiteral("---") : a->text());
            qInfo("[logout] menu visible=%d size=%dx%d actions=%s",
                  int(m->isVisible()), m->width(), m->height(),
                  qPrintable(texts.join(QStringLiteral(" | "))));
            if (!prefix.isEmpty())
                m->grab().save(prefix + QStringLiteral("_menu.png"));
        });
        QTimer::singleShot(2300, menu, [menu]() {
            if (auto *act = menu->findChild<QAction *>(QStringLiteral("act_logout")))
                act->trigger();      // 触发 logout()：清会话 → 发信号 → 关主界面
        });
        QTimer::singleShot(6000, []() { qApp->quit(); });   // 兜底，防止流程卡住

        a.exec();                    // 主界面关闭（最后一个窗口）→ 事件循环退出

        report("after-close");
        auto *am = menu->findChild<QMenu *>(QStringLiteral("avatarMenu"));
        qInfo("[logout] after-close mainVisible=%d menuVisible=%d activePopup=%d",
              int(menu->isVisible()),
              int(am != nullptr && am->isVisible()),
              int(QApplication::activePopupWidget() != nullptr));

        // 模拟 main 的登录循环：主界面关闭后弹出登录页（取消 → 退出程序）
        loadlogin dlg;
        dlg.show();
        QTimer::singleShot(900, &dlg, [&dlg, prefix]() {
            qInfo("[logout] login dialog visible=%d title=%s",
                  int(dlg.isVisible()), qPrintable(dlg.windowTitle()));
            if (!prefix.isEmpty())
                dlg.grab().save(prefix + QStringLiteral("_login.png"));
            dlg.reject();
        });
        dlg.exec();
        return 0;
    }

    // 调试用：--preview-abort <url> <delayMs> <rounds>
    // 反复"启动预览→delay 后立即停止"，测量 stopPreview 耗时（排查线程停不下来）
    if (arg1 == QStringLiteral("--preview-abort"))
    {
        const QString url = arg2;
        const int delay = args.value(2).toInt() > 0 ? args.value(2).toInt() : 200;
        const int rounds = args.value(3).toInt() > 0 ? args.value(3).toInt() : 8;
        QTimer::singleShot(100, [url, delay, rounds]() {
            for (int i = 0; i < rounds; ++i)
            {
                auto *p = new PreviewPlayer;
                p->startPreview(url);
                QThread::msleep(delay);
                QElapsedTimer t;
                t.start();
                p->stopPreview();            // 只置标志、立即返回（不再阻塞 GUI 线程）
                const bool done = p->wait(6000);   // 调试口径：等线程真正退出的耗时
                qInfo("[pabort] round=%d delay=%d stop_ms=%lld finished=%d",
                      i, delay, static_cast<long long>(t.elapsed()), int(done));
                if (done)
                    delete p;                // 未退出则让它 finished 后自毁，不能强删
            }
            qApp->quit();
        });
        return a.exec();
    }

    // 调试用：--preview-cycle <张数> <间隔ms> 模拟鼠标连续扫过首页多张卡片
    if (arg1 == QStringLiteral("--preview-cycle"))
    {
        const int count = args.value(1).toInt() > 0 ? args.value(1).toInt() : 6;
        const int gap = args.value(2).toInt() > 0 ? args.value(2).toInt() : 300;
        auto *menu = new VideoMenu;
        menu->show();
        for (int i = 0; i < count; ++i)
        {
            QTimer::singleShot(1500 + i * gap, menu, [menu, i]() {
                qInfo("[cycle] hover row=%d", i);
                menu->debugHoverRow(i);
            });
        }
        QTimer::singleShot(1500 + count * gap + 1200, menu, [menu]() {
            qInfo("[cycle] stopping previews");
            menu->close();
        });
        QTimer::singleShot(1500 + count * gap + 2500, []() { qApp->quit(); });
        return a.exec();
    }

    if (arg1 == QStringLiteral("--go-live"))
    {
        NetClient::instance()->login(QStringLiteral("13900000001"), QStringLiteral("123456"));
        VideoMenu menu;
        menu.show();

        auto findStudio = []() -> QWidget * {
            for (QWidget *w : QApplication::topLevelWidgets())
                if (w->isVisible() && w->findChild<QPushButton *>(QStringLiteral("pb_start")))
                    return w;
            return nullptr;
        };

        QTimer::singleShot(1200, &menu, [&menu]() { menu.showPage(1); });
        QTimer::singleShot(2000, &menu, [&menu]() {
            if (auto *btn = menu.findChild<QPushButton *>(QStringLiteral("pb_goLive")))
                btn->click();
        });
        QTimer::singleShot(4500, &menu, [findStudio]() {
            QWidget *studio = findStudio();
            fprintf(stderr, "[go-live] studio=%p\n", static_cast<void *>(studio));
            if (studio != nullptr)
                if (auto *btn = studio->findChild<QPushButton *>(QStringLiteral("pb_start")))
                    btn->click();
        });
        const int totalMs = args.value(3).toInt() > 0 ? args.value(3).toInt() * 1000 : 9500;
        QTimer::singleShot(totalMs, &menu, [findStudio, arg2]() {
            QWidget *studio = findStudio();
            fprintf(stderr, "[go-live] shot studio=%p\n", static_cast<void *>(studio));
            if (studio != nullptr && !arg2.isEmpty())
                studio->grab().save(arg2);
            qApp->quit();
        });
        return a.exec();
    }

    // 调试用：--ws-auth-fail <秒> 用无效 token 连推送，验证"1008 后不再重连"
    if (arg1 == QStringLiteral("--ws-auth-fail"))
    {
        auto *client = new LivePushClient;
        QObject::connect(client, &LivePushClient::authRejected, []() {
            qInfo("[debug] authRejected signal received");
        });
        client->connectToServer(QStringLiteral("192.168.81.130"), 8082,
                                QStringLiteral("deadbeefdeadbeefdeadbeefdeadbeef"));
        const int seconds = arg2.toInt() > 0 ? arg2.toInt() : 13;
        QTimer::singleShot(seconds * 1000, [client]() { qApp->quit(); });
        return a.exec();
    }

    // 调试用：--live-watch <秒> 自动登录并停在直播页，观察 WebSocket 推送
    if (arg1 == QStringLiteral("--live-watch"))
    {
        // 推送需要 token，先登录（和 --shot 一致的最小账号）
        NetClient::instance()->login(QStringLiteral("13900000001"), QStringLiteral("123456"));
        VideoMenu menu;
        menu.show();
        QTimer::singleShot(800, &menu, [&menu]() { menu.showPage(1); });
        const int seconds = arg2.toInt() > 0 ? arg2.toInt() : 20;
        QTimer::singleShot(seconds * 1000, []() { qApp->quit(); });
        return a.exec();
    }

    // 调试用：--push <rtmpUrl> <png> 打开直播工作室、自动开播、5 秒后截图
    // 调试用：--live-states <前缀> 自动遍历"桌面+摄像头 / 仅桌面 / 仅摄像头 / 离开"四种状态，
    // 并在直播中验证三个开关是否可用。抓图供人工核对，同时把状态写进日志。
    // 调试用：--push-long <url> <秒> 纯推流、不做任何切换，用于隔离服务端/编码链路问题
    if (arg1 == QStringLiteral("--push-long"))
    {
        auto *live = new LiveWindow();
        live->setStreamUrl(arg2);
        live->show();
        QTimer::singleShot(1500, live, [live]() {
            if (auto *btn = live->findChild<QPushButton *>(QStringLiteral("pb_start")))
                btn->click();
        });
        int sec = args.value(2).toInt();
        if (sec <= 0)
            sec = 20;
        QTimer::singleShot(sec * 1000, live, []() { qApp->quit(); });
        return a.exec();
    }

    if (arg1 == QStringLiteral("--live-states"))
    {
        auto *live = new LiveWindow();
        live->setStreamUrl(arg2.isEmpty() ? QStringLiteral("rtmps://192.168.81.130:1936/live/dbg")
                                          : arg2);
        live->show();

        // args 不含程序名：args[0]=--live-states, args[1]=URL, args[2]=截图前缀
        const QString prefix = args.value(2);

        qInfo("[states] start prefix=%s", qPrintable(prefix));
        auto shot = [live, prefix](const QString &tag) {
            qInfo("[states] shot %s", qPrintable(tag));
            if (prefix.isEmpty())
                return;
            const QString path = QStringLiteral("%1_%2.png").arg(prefix, tag);
            const bool ok = live->grab().save(path);
            qInfo("[states] saved %s ok=%d", qPrintable(path), int(ok));
        };
        auto box = [live](const char *name) {
            return live->findChild<QCheckBox *>(QString::fromLatin1(name));
        };
        auto setBox = [box](const char *name, bool on) {
            if (auto *b = box(name))
                b->setChecked(on);      // 触发 toggled，走真实业务逻辑
        };

        QTimer::singleShot(1200, live, [=]() {
            setBox("cb_desktop", true);
            setBox("cb_camera", true);
        });
        QTimer::singleShot(3200, live, [=]() { shot(QStringLiteral("1_desktop_camera")); });
        QTimer::singleShot(3600, live, [=]() { setBox("cb_camera", false); });
        QTimer::singleShot(4600, live, [=]() { shot(QStringLiteral("2_desktop_only")); });
        QTimer::singleShot(5000, live, [=]() {
            setBox("cb_camera", true);
            setBox("cb_desktop", false);
        });
        QTimer::singleShot(6600, live, [=]() { shot(QStringLiteral("3_camera_only")); });
        QTimer::singleShot(7000, live, [=]() { setBox("cb_camera", false); });
        QTimer::singleShot(8000, live, [=]() { shot(QStringLiteral("4_away")); });

        // 恢复桌面+摄像头，开播，验证直播中开关可用
        QTimer::singleShot(8400, live, [=]() {
            setBox("cb_desktop", true);
            setBox("cb_camera", true);
            if (auto *btn = live->findChild<QPushButton *>(QStringLiteral("pb_start")))
                btn->click();
        });
        QTimer::singleShot(11500, live, [=]() {
            if (auto *c = box("cb_camera"))
                qInfo("[states] live: cameraBox enabled=%d checked=%d",
                      int(c->isEnabled()), int(c->isChecked()));
            if (auto *d = box("cb_desktop"))
                qInfo("[states] live: desktopBox enabled=%d checked=%d",
                      int(d->isEnabled()), int(d->isChecked()));
            if (auto *a = box("cb_audio"))
                qInfo("[states] live: audioBox enabled=%d checked=%d",
                      int(a->isEnabled()), int(a->isChecked()));
            shot(QStringLiteral("5_live_desktop_camera"));
        });
        QTimer::singleShot(12500, live, [=]() { setBox("cb_camera", false); });
        QTimer::singleShot(14000, live, [=]() { shot(QStringLiteral("6_live_desktop_only")); });
        QTimer::singleShot(14500, live, [=]() { setBox("cb_desktop", false); });
        QTimer::singleShot(15500, live, [=]() { shot(QStringLiteral("7_live_away")); });

        // 恢复桌面，验证"关掉摄像头小窗 = 关摄像头"
        QTimer::singleShot(16500, live, [=]() {
            setBox("cb_desktop", true);
            setBox("cb_camera", true);
        });
        QTimer::singleShot(18000, live, [=]() {
            for (QWidget *w : QApplication::topLevelWidgets())
            {
                if (auto *cw = qobject_cast<CameraWindow *>(w))
                {
                    qInfo("[states] closing camera window");
                    cw->close();       // 走 closeEvent -> SIG_closeRequested
                }
            }
        });
        QTimer::singleShot(19000, live, [=]() {
            if (auto *c = box("cb_camera"))
                qInfo("[states] after window close: cameraBox checked=%d", int(c->isChecked()));
            shot(QStringLiteral("8_after_window_close"));
        });
        // 直播中切声音：必须持续出帧（静音帧维持音画时间轴），不能卡流
        QTimer::singleShot(20000, live, [=]() { setBox("cb_audio", false); });
        QTimer::singleShot(24000, live, [=]() { setBox("cb_audio", true); });
        QTimer::singleShot(26000, live, [=]() {
            if (auto *a = box("cb_audio"))
                qInfo("[states] audio toggled back: checked=%d", int(a->isChecked()));
            shot(QStringLiteral("9_audio_toggled"));
        });
        QTimer::singleShot(29000, live, [=]() { qApp->quit(); });
        return a.exec();
    }

    if (arg1 == QStringLiteral("--push"))
    {
        auto *live = new LiveWindow();
        live->setAttribute(Qt::WA_DeleteOnClose);
        live->setStreamUrl(arg2);
        live->show();
        QTimer::singleShot(1500, live, [live]() {
            if (auto *btn = live->findChild<QPushButton *>(QStringLiteral("pb_start")))
                btn->click();
        });
        QTimer::singleShot(6000, live, [live, arg3]() {
            if (!arg3.isEmpty())
                live->grab().save(arg3);
            qApp->quit();
        });
        return a.exec();
    }

    VideoMenu menu;

    // 退出登录：关闭主界面（最后一个窗口关闭会让事件循环退出），
    // 随后由文件末尾的登录循环回到登录页，与首次启动走同一条路。
    bool logoutRequested = false;
    QObject::connect(&menu, &VideoMenu::SIG_logoutRequested, &menu,
                     [&menu, &logoutRequested]() {
        logoutRequested = true;
        menu.close();
    });

    menu.show();
    menu.raise();
    menu.activateWindow();

    if (arg1 == QStringLiteral("--shot"))
    {
        // 预览模式也先登录：收藏/历史这些页面没有 token 就是空的，截图看不出问题
        NetClient::instance()->login(QStringLiteral("13900000001"), QStringLiteral("123456"));

        if (!arg3.isEmpty())
        {
            const int page = arg3.toInt();
            QTimer::singleShot(1200, &menu, [&menu, page]() { menu.showPage(page); });
        }

        // 第 4 个位置参数可选：当作搜索词，用来验证搜索链路
        const QString keyword = args.value(3);
        if (!keyword.isEmpty())
        {
            if (auto *edit = menu.findChild<QLineEdit *>(QStringLiteral("le_search")))
                edit->setText(keyword);
            QTimer::singleShot(400, &menu, [&menu]() {
                QMetaObject::invokeMethod(&menu, "onSearch", Qt::QueuedConnection);
            });
        }

        QTimer::singleShot(2600, [&menu, arg2]() {
            menu.grab().save(arg2);
            qApp->quit();
        });
    }

    // 调试用：--tv-play <png> 进电视页并点击第一个频道（复现播放崩溃）
    if (arg1 == QStringLiteral("--tv-play"))
    {
        VideoMenu menu;
        menu.show();
        QTimer::singleShot(1000, &menu, [&menu]() { menu.debugPlayFirstTvChannel(); });
        QTimer::singleShot(4500, [arg2]() {
            if (QWidget *active = QApplication::activeWindow())
                active->grab().save(arg2);
            qApp->quit();
        });
        return a.exec();
    }

    // 调试用：--failures <png> 打开"转码失败任务"面板并截图
    if (arg1 == QStringLiteral("--failures"))
    {
        VideoMenu menu;
        menu.show();
        QTimer::singleShot(900, &menu, [&menu]() { menu.showFailedTasks(); });
        QTimer::singleShot(2800, [arg2]() {
            if (QWidget *active = QApplication::activeWindow())
                active->grab().save(arg2);
            qApp->quit();
        });
        return a.exec();
    }

    // 调试用：--hover <png> 首页加载后对第一张卡片触发悬停预览并截图
    if (arg1 == QStringLiteral("--hover"))
    {
        VideoMenu menu;
        menu.show();
        QTimer::singleShot(1600, &menu, [&menu]() { menu.debugHoverFirst(); });
        QTimer::singleShot(4200, &menu, [&menu, arg2]() {
            if (!arg2.isEmpty())
                menu.grab().save(arg2);
            qApp->quit();
        });
        return a.exec();
    }

    // 调试用：--category <code> <png> 按分类加载后截图（验证分类目录读取）
    if (arg1 == QStringLiteral("--category"))
    {
        VideoMenu menu;
        menu.show();
        menu.showCategory(arg2);
        QTimer::singleShot(2600, &menu, [&menu, arg3]() {
            if (!arg3.isEmpty())
                menu.grab().save(arg3);
            qApp->quit();
        });
        return a.exec();
    }

    // 调试用：--scan <dir> <png> 扫描目录后截图（验证本地媒体库）
    if (arg1 == QStringLiteral("--scan"))
    {
        VideoMenu menu;
        menu.show();
        menu.scanFolder(arg2);
        menu.showPage(5);   // 本地媒体库（删除短视频后索引前移）
        QTimer::singleShot(4000, &menu, [&menu, arg3]() {
            if (!arg3.isEmpty())
                menu.grab().save(arg3);
            qApp->quit();
        });
        return a.exec();
    }

    // 调试用：--upload <file> <png> 直接投递一个上传任务，8 秒后截图
    if (arg1 == QStringLiteral("--upload"))
    {
        VideoMenu menu;
        menu.show();

        // 上传接口要 token，调试模式先用测试账号登录
        NetClient::instance()->login(QStringLiteral("13900000001"), QStringLiteral("123456"));
        QTimer::singleShot(1200, &menu, [&menu, arg2]() {
            menu.enqueueUpload(QStringList{arg2});
        });
        QTimer::singleShot(8000, &menu, [&menu, arg3]() {
            if (!arg3.isEmpty())
                menu.grab().save(arg3);
            qApp->quit();
        });
        return a.exec();
    }

    // 调试用：--play <url> <png> 用播放器打开地址，缓冲 4 秒后截图
    // 调试用：--play-close <url> <png> <秒> 播放一段时间后关窗，验证不会崩
    if (arg1 == QStringLiteral("--play-close"))
    {
        auto *dialog = new Dialog();
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->playMedia(arg2, QStringLiteral("关窗测试"));
        dialog->show();
        int sec = args.value(4).toInt();
        if (sec <= 0)
            sec = 6;
        // 注意：dialog 设了 WA_DeleteOnClose，关窗即销毁，
        // 之后任何访问都是野指针，所以截图必须在关窗之前拍。
        QPointer<Dialog> guard(dialog);
        QTimer::singleShot((sec - 1) * 1000, [guard, arg3]() {
            if (guard && !arg3.isEmpty())
                guard->grab().save(arg3);
        });
        QTimer::singleShot(sec * 1000, [guard]() {
            if (guard)
                guard->close();
        });
        QTimer::singleShot((sec + 2) * 1000, []() { qApp->quit(); });
        return a.exec();
    }

    if (arg1 == QStringLiteral("--play"))
    {
        auto *dialog = new Dialog();
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        // 第 4 个位置参数可选：起始秒数（验证续播）
        dialog->playMedia(arg2, QStringLiteral("播放测试"), args.value(3).toInt());
        dialog->show();
        QTimer::singleShot(4000, [dialog, arg3]() {
            if (!arg3.isEmpty())
                dialog->grab().save(arg3);
            qApp->quit();
        });
        return a.exec();
    }

    // 调试用：--play-multi <url> <n> <seconds> 同时开 N 个播放窗口
    // （模拟在收藏/历史/本地连续点开多张卡片而不关旧窗口）
    if (arg1 == QStringLiteral("--play-multi"))
    {
        const int count = qBound(1, args.value(2).toInt(), 8);
        const int seconds = args.value(3).toInt() > 0 ? args.value(3).toInt() : 10;
        for (int i = 0; i < count; ++i)
        {
            auto *dialog = new Dialog();
            dialog->setAttribute(Qt::WA_DeleteOnClose);
            dialog->playMedia(arg2, QStringLiteral("多窗口测试%1").arg(i));
            dialog->show();
        }
        QTimer::singleShot(seconds * 1000, []() { qApp->quit(); });
        return a.exec();
    }

    // 调试用：--play-cycle <url> <rounds> <msPerRound> [startSec]
    // 打开 → 播放 → 关闭 → 再开，模拟在收藏/历史/本地之间连续点播
    if (arg1 == QStringLiteral("--play-cycle"))
    {
        const int rounds = args.value(2).toInt() > 0 ? args.value(2).toInt() : 6;
        const int gap = args.value(3).toInt() > 0 ? args.value(3).toInt() : 1200;
        const int startSec = args.value(4).toInt();
        for (int i = 0; i < rounds; ++i)
        {
            QTimer::singleShot(i * gap, [i, gap, startSec, arg2]() {
                auto *dialog = new Dialog();
                dialog->setAttribute(Qt::WA_DeleteOnClose);
                dialog->playMedia(arg2, QStringLiteral("循环测试%1").arg(i), startSec);
                dialog->show();
                QTimer::singleShot(gap - 200, dialog, [dialog]() { dialog->close(); });
            });
        }
        QTimer::singleShot(rounds * gap + 1500, []() { qApp->quit(); });
        return a.exec();
    }

    int ret = a.exec();

    // 退出登录后：主界面已关闭 → 直接回到登录页；登录成功再重新进入主界面。
    // 取消/关闭登录页则退出程序，与首次启动时"关闭登录框即退出"保持一致。
    while (logoutRequested)
    {
        logoutRequested = false;

        loadlogin login;
        if (login.exec() != QDialog::Accepted)
            return 0;

        menu.resumeAfterLogin();
        menu.show();
        menu.raise();
        menu.activateWindow();
        ret = a.exec();
    }
    return ret;
}
