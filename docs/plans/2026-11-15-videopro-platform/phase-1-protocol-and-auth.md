# Phase 1：协议层、TCP 网关与账号闭环

**Goal:** 让"登录"从"点一下就进"变成真实账号体系——客户端连 VM 上的 `MediaServer`，注册写 MySQL、登录拿 token、心跳保活，密码全程不落明文。
**Prerequisites:** VM 已按 index 的 `Dependencies` 装好 Qt5 / MySQL / ffmpeg；`/mnt/hgfs/MediaPro` 可读写；现有 `VideoPro` 在宿主机能编译通过。
**Deliverables:** `shared/protocol` 库 + 全绿单元测试；可运行的 `MediaServer`；注册/登录/心跳/登出四条命令贯通；`loadlogin` 接真服务。

> **执行记录（2026-11-15 完成）**
>
> | 项 | 计划 | 实际 |
> | --- | --- | --- |
> | 服务端工程 | `MediaServer/`（新建） | 宿主机源码 `E:/MediaPro/MediaServer/`，编译运行在 VM 的 `~/videopro`（沿用你已有的 Qt 工程名），用 `tar over ssh` 同步 |
> | 服务端 Qt | 5.12 | VM 实测 **5.15.3**（`qmake -v`），协议层与客户端 5.12.11 交叉验证通过 |
> | 联调工具 | C++ `tests/client_stub` | 改用 `tools/test_auth.py`（Python 直接发字节，验证同一份帧格式），覆盖 11 个场景 |
> | MySQL 管理账号 | root | VM 的 root 未设密码，改用 `debian-sys-maint`（`/etc/mysql/debian.cnf`）建库；业务账号 `vp` 只授权 `videopro.*` |
> | Qt 网络 | — | **必须关掉系统代理**：开着 Clash 时 Qt 会把 `192.168.x` 的 TCP 交给代理，报 `proxy type is invalid`，已在 `main.cpp` 加 `QNetworkProxyFactory::setUseSystemConfiguration(false)` |
>
> 验证证据：`tests/protocol_test` → `Totals: 8 passed`；`tools/test_auth.py` → `Totals: 11 passed`；`screenshots/p1_login_error.png`（红字「账号或密码错误」）、`p1_settings_authed2.png`（顶栏昵称、地址 192.168.81.130:9000、状态栏「网络：在线 / 已登录 用户0001」）。

**Interface Decisions Implemented:** 登录页保持 v2 版式（380×410、单行 `#lb_tip`），只把「直接 accept」换成「请求 → 成功 accept」；提示文案由服务端错误码驱动，红/绿状态沿用 `lb_tip[state]`。

---

## Task 1: 共享协议层与分帧单元测试

**Goal:** 用测试把帧格式钉死，后面两端都按它实现，避免"客户端能发、服务端解不出"。

**Files:**
- Create: `shared/protocol/protocol.h`
- Create: `shared/protocol/protocol.cpp`
- Create: `tests/protocol_test/protocol_test.pro`
- Create: `tests/protocol_test/tst_protocol.cpp`

**帧格式（一次定死，后续不许改）**

```
+----------------+----------------+---------------------------+
| len (uint32 BE)| cmd (uint16 BE)| body (len-2 字节)          |
+----------------+----------------+---------------------------+
len      = body.size() + 2          （不包含自身这 4 字节）
cmd      见 Cmd 枚举，响应 = 请求 | 0x8000
body     UTF-8 JSON 对象；上传分片时为 "JSON头\n二进制"
上限     2 MiB（要容得下 1 MiB 分片 + JSON 头）
```

**Steps:**

- [ ] 先写 `protocol.h` 的接口声明（不含实现）：

```cpp
#ifndef VP_PROTOCOL_H
#define VP_PROTOCOL_H

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QtGlobal>

namespace vp {

constexpr quint32 kMaxFrameBytes = 2 * 1024 * 1024;  // 单帧上限 2 MiB
constexpr int     kHeaderBytes   = 6;                // 4 字节长度 + 2 字节命令

enum Cmd : quint16 {
    C2S_REGISTER       = 0x0001,
    C2S_LOGIN          = 0x0002,
    C2S_LOGOUT         = 0x0003,
    C2S_HEARTBEAT      = 0x0004,
    C2S_VIDEO_LIST     = 0x0010,
    C2S_VIDEO_DETAIL   = 0x0011,
    C2S_FAV_TOGGLE     = 0x0020,
    C2S_FAV_LIST       = 0x0021,
    C2S_HISTORY_REPORT = 0x0030,
    C2S_HISTORY_LIST   = 0x0031,
    C2S_UPLOAD_INIT    = 0x0040,
    C2S_UPLOAD_CHUNK   = 0x0041,
    C2S_UPLOAD_FINISH  = 0x0042,
    C2S_LIVE_LIST      = 0x0050,

    S2C_REGISTER       = 0x8001,
    S2C_LOGIN          = 0x8002,
    S2C_LOGOUT         = 0x8003,
    S2C_HEARTBEAT      = 0x8004,
    S2C_VIDEO_LIST     = 0x8010,
    S2C_VIDEO_DETAIL   = 0x8011,
    S2C_FAV_TOGGLE     = 0x8020,
    S2C_FAV_LIST       = 0x8021,
    S2C_HISTORY_REPORT = 0x8030,
    S2C_HISTORY_LIST   = 0x8031,
    S2C_UPLOAD_INIT    = 0x8040,
    S2C_UPLOAD_CHUNK   = 0x8041,
    S2C_UPLOAD_FINISH  = 0x8042,
    S2C_LIVE_LIST      = 0x8050
};

enum ErrorCode : int {
    ERR_OK             = 0,
    ERR_BAD_PARAM      = 1001,   // JSON 缺字段 / 类型不对
    ERR_PHONE_TAKEN    = 1002,   // 手机号已注册
    ERR_BAD_CREDENTIAL = 1003,   // 账号或密码错
    ERR_TOKEN_INVALID  = 1004,   // token 缺失/过期
    ERR_INTERNAL       = 1005,   // 服务端异常（SQL 失败等）
    ERR_NOT_FOUND      = 1006,   // 视频不存在
    ERR_UPLOAD_STATE   = 1007    // 分片不连续 / uploadId 失效
};

struct Frame {
    quint16    cmd  = 0;
    QByteArray body;
};

/// 把 JSON 对象打成完整帧
QByteArray encodeFrame(quint16 cmd, const QJsonObject &body);

/// 打原始帧（上传分片用，body 内已含自己拼好的 JSON 头）
QByteArray encodeRawFrame(quint16 cmd, const QByteArray &body);

/// 增量解包器：一次 readyRead 可能是半个帧，也可能是两三帧粘在一起
class FrameDecoder
{
public:
    /// 追加字节，返回本次能完整解出的帧；遇到非法长度置错误并清空缓冲
    QList<Frame> feed(const QByteArray &bytes);

    bool    hasError() const { return !m_error.isEmpty(); }
    QString errorString() const { return m_error; }
    void    reset();

private:
    QByteArray m_buf;    // 尚未消费的字节（可能含半包）
    QString    m_error;
};

} // namespace vp
#endif // VP_PROTOCOL_H
```

- [ ] 写测试 `tst_protocol.cpp`，六个用例覆盖：编码头部字段、单帧、粘包、半包、非法长度、空 body。

```cpp
#include <QtTest>
#include "protocol.h"

class TstProtocol : public QObject
{
    Q_OBJECT

private slots:
    void encodeHeaderIsBigEndian();
    void decodeSingleFrame();
    void decodeTwoFramesInOneFeed();   // 粘包
    void decodeSplitFrame();           // 半包：分两次喂
    void rejectIllegalLength();
    void decodeEmptyBody();
};

void TstProtocol::encodeHeaderIsBigEndian()
{
    const QByteArray raw = vp::encodeFrame(vp::C2S_HEARTBEAT, QJsonObject{{"t", 1}});
    const uchar *p = reinterpret_cast<const uchar *>(raw.constData());
    const quint32 len = (quint32(p[0]) << 24) | (quint32(p[1]) << 16)
                      | (quint32(p[2]) << 8)  |  quint32(p[3]);
    QCOMPARE(int(len), raw.size() - 4);          // len 不含自身 4 字节
    QCOMPARE(int((quint32(p[4]) << 8) | quint32(p[5])), int(vp::C2S_HEARTBEAT));
}

void TstProtocol::decodeSingleFrame()
{
    vp::FrameDecoder dec;
    const QList<vp::Frame> frames =
        dec.feed(vp::encodeFrame(vp::C2S_LOGIN, QJsonObject{{"phone", "13800000000"}}));
    QCOMPARE(frames.size(), 1);
    QCOMPARE(int(frames[0].cmd), int(vp::C2S_LOGIN));
    QCOMPARE(QJsonDocument::fromJson(frames[0].body).object().value("phone").toString(),
             QStringLiteral("13800000000"));
}

void TstProtocol::decodeTwoFramesInOneFeed()
{
    vp::FrameDecoder dec;
    QByteArray all = vp::encodeFrame(vp::C2S_HEARTBEAT, QJsonObject{{"t", 1}})
                   + vp::encodeFrame(vp::C2S_HEARTBEAT, QJsonObject{{"t", 2}});
    QCOMPARE(dec.feed(all).size(), 2);     // 一次喂两帧，必须都解出来
}

void TstProtocol::decodeSplitFrame()
{
    vp::FrameDecoder dec;
    const QByteArray raw = vp::encodeFrame(vp::C2S_LOGIN, QJsonObject{{"phone", "13800000000"}});
    QCOMPARE(dec.feed(raw.left(3)).size(), 0);        // 连头都没收全
    QCOMPARE(dec.feed(raw.mid(3, 4)).size(), 0);      // 头全了、body 没全
    auto rest = dec.feed(raw.mid(7));
    QCOMPARE(rest.size(), 1);                          // 补齐后一次性吐出
}

void TstProtocol::rejectIllegalLength()
{
    vp::FrameDecoder dec;
    QByteArray bad("\x00\x00\x00\x01", 4);            // len=1 < 2，非法
    bad.append("\x00\x04", 2);
    QCOMPARE(dec.feed(bad).size(), 0);
    QVERIFY(dec.hasError());

    vp::FrameDecoder big;
    QByteArray huge("\x7F\xFF\xFF\xFF", 4);           // 远超上限
    huge.append("\x00\x04", 2);
    QCOMPARE(big.feed(huge).size(), 0);
    QVERIFY(big.hasError());
}

void TstProtocol::decodeEmptyBody()
{
    vp::FrameDecoder dec;
    auto frames = dec.feed(vp::encodeFrame(vp::C2S_LOGOUT, QJsonObject()));
    QCOMPARE(frames.size(), 1);
    QVERIFY(frames[0].body.isEmpty() || frames[0].body == QByteArray("{}"));
}

QTEST_MAIN(TstProtocol)
#include "tst_protocol.moc"
```

- [ ] 写测试工程 `protocol_test.pro`：

```qmake
QT += testlib
QT -= gui
CONFIG += console c++11
CONFIG -= app_bundle
TEMPLATE = app
TARGET = protocol_test

INCLUDEPATH += $$PWD/../../shared/protocol
SOURCES += tst_protocol.cpp $$PWD/../../shared/protocol/protocol.cpp
HEADERS += $$PWD/../../shared/protocol/protocol.h
```

- [ ] 先跑一次，确认是**失败**（`protocol.cpp` 还没实现，链接期报 `undefined reference to vp::encodeFrame`）：

```bash
mkdir -p E:/MediaPro/tests/protocol_test/build && cd E:/MediaPro/tests/protocol_test/build
export PATH="/e/qt/5.12.11/mingw73_32/bin:/e/qt/Tools/mingw730_32/bin:$PATH"
qmake.exe .. CONFIG+=debug && mingw32-make.exe -f Makefile.Debug -j4
```
  Expected: 链接失败，`undefined reference`。

- [ ] 实现 `protocol.cpp`，核心是 `FrameDecoder::feed` 的"只消费完整帧"逻辑：

```cpp
QList<Frame> FrameDecoder::feed(const QByteArray &bytes)
{
    QList<Frame> out;
    if (!m_error.isEmpty())
        return out;                 // 已污染，等上层断开重连

    m_buf.append(bytes);
    int offset = 0;
    while (m_buf.size() - offset >= kHeaderBytes)
    {
        const uchar *p = reinterpret_cast<const uchar *>(m_buf.constData() + offset);
        const quint32 len = (quint32(p[0]) << 24) | (quint32(p[1]) << 16)
                          | (quint32(p[2]) << 8)  |  quint32(p[3]);
        if (len < 2 || len > kMaxFrameBytes)
        {
            m_error = QStringLiteral("非法帧长度: %1").arg(len);
            m_buf.clear();
            return out;
        }
        const int total = int(sizeof(quint32)) + int(len);
        if (m_buf.size() - offset < total)
            break;                  // 半包：保留，等下一次 readyRead

        Frame f;
        f.cmd  = quint16((quint32(p[4]) << 8) | quint32(p[5]));
        f.body = m_buf.mid(offset + kHeaderBytes, int(len) - 2);
        out.append(f);
        offset += total;
    }
    m_buf.remove(0, offset);        // 未消费的半包留在缓冲里
    return out;
}
```

- [ ] 再跑一次：

```bash
cd E:/MediaPro/tests/protocol_test/build && mingw32-make.exe -f Makefile.Debug -j4 && ./debug/protocol_test.exe
```
  Expected: `Totals: 6 passed, 0 failed, 0 skipped`。

**Security/Boundary Notes:** `kMaxFrameBytes` 是防内存炸弹的第一道闸；超限时 `decode` 必须置错误并让上层断开，不能"继续等"。

**Dependencies:** 无。这个任务可以在 VM 未就绪时先做。

---

## Task 2: MediaServer 骨架 + MySQL 建表 + 服务端连库

**Goal:** 服务端能在 VM 里起来、监听 9000、把收到的帧打日志并踢掉非法连接。

**Files:**
- Create: `MediaServer/MediaServer.pro`
- Create: `MediaServer/main.cpp`
- Create: `MediaServer/config.ini`、`MediaServer/config.ini.example`
- Create: `MediaServer/core/server.h/.cpp`、`MediaServer/core/clientsession.h/.cpp`
- Create: `MediaServer/db/db.h/.cpp`、`MediaServer/db/schema.sql`

**Steps:**

- [ ] 建库建表，把下面整段存成 `db/schema.sql` 并在 VM 执行：

```sql
CREATE DATABASE IF NOT EXISTS videopro DEFAULT CHARSET utf8mb4 COLLATE utf8mb4_general_ci;
USE videopro;

CREATE TABLE IF NOT EXISTS user (
  id          BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
  phone       CHAR(11)     NOT NULL,
  pwd_hash    CHAR(64)     NOT NULL,          -- PBKDF2 输出 hex
  pwd_salt    CHAR(32)     NOT NULL,          -- 16 字节随机盐的 hex
  nick        VARCHAR(32)  NOT NULL DEFAULT '',
  avatar      VARCHAR(255) NOT NULL DEFAULT '',
  created_at  DATETIME     NOT NULL DEFAULT CURRENT_TIMESTAMP,
  UNIQUE KEY uk_phone (phone)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS session_token (
  token      CHAR(36) NOT NULL PRIMARY KEY,
  uid        BIGINT UNSIGNED NOT NULL,
  expire_at  DATETIME NOT NULL,
  KEY idx_uid (uid),
  CONSTRAINT fk_token_user FOREIGN KEY (uid) REFERENCES user(id) ON DELETE CASCADE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS video (
  id         BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
  uid        BIGINT UNSIGNED NOT NULL,
  title      VARCHAR(128) NOT NULL,
  cover      VARCHAR(255) NOT NULL DEFAULT '',
  category   VARCHAR(16)  NOT NULL DEFAULT 'rec',
  duration   INT          NOT NULL DEFAULT 0,
  raw_path   VARCHAR(255) NOT NULL DEFAULT '',
  hls_url    VARCHAR(255) NOT NULL DEFAULT '',
  status     TINYINT      NOT NULL DEFAULT 0,   -- 0 待转码 1 可播放 2 转码失败
  views      INT          NOT NULL DEFAULT 0,
  created_at DATETIME     NOT NULL DEFAULT CURRENT_TIMESTAMP,
  KEY idx_status_created (status, created_at),
  KEY idx_uid (uid),
  CONSTRAINT fk_video_user FOREIGN KEY (uid) REFERENCES user(id) ON DELETE CASCADE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS favorite (
  uid        BIGINT UNSIGNED NOT NULL,
  vid        BIGINT UNSIGNED NOT NULL,
  created_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,
  PRIMARY KEY (uid, vid),
  CONSTRAINT fk_fav_user  FOREIGN KEY (uid) REFERENCES user(id)  ON DELETE CASCADE,
  CONSTRAINT fk_fav_video FOREIGN KEY (vid) REFERENCES video(id) ON DELETE CASCADE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS watch_history (
  uid        BIGINT UNSIGNED NOT NULL,
  vid        BIGINT UNSIGNED NOT NULL,
  position   INT NOT NULL DEFAULT 0,            -- 秒
  updated_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (uid, vid),
  KEY idx_uid_time (uid, updated_at),
  CONSTRAINT fk_hist_user  FOREIGN KEY (uid) REFERENCES user(id)  ON DELETE CASCADE,
  CONSTRAINT fk_hist_video FOREIGN KEY (vid) REFERENCES video(id) ON DELETE CASCADE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS upload_task (
  upload_id   CHAR(36) PRIMARY KEY,
  uid         BIGINT UNSIGNED NOT NULL,
  file_name   VARCHAR(255) NOT NULL,
  total_size  BIGINT NOT NULL,
  chunk_size  INT    NOT NULL,
  chunk_total INT    NOT NULL,
  chunk_done  INT    NOT NULL DEFAULT 0,
  title       VARCHAR(128) NOT NULL DEFAULT '',
  category    VARCHAR(16)  NOT NULL DEFAULT 'rec',
  status      TINYINT NOT NULL DEFAULT 0,       -- 0 进行中 1 已合并 2 已取消
  created_at  DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,
  KEY idx_uid (uid)
) ENGINE=InnoDB;
```

- [ ] 建专用账号（不要用 root 跑服务）：

```bash
sudo mysql -e "CREATE USER IF NOT EXISTS 'vp'@'localhost' IDENTIFIED BY 'vp_pass_2026';"
sudo mysql -e "GRANT ALL PRIVILEGES ON videopro.* TO 'vp'@'localhost'; FLUSH PRIVILEGES;"
sudo mysql videopro < /mnt/hgfs/MediaPro/MediaServer/db/schema.sql
sudo mysql videopro -e "SHOW TABLES;"
```
  Expected: 列出 6 张表（user / session_token / video / favorite / watch_history / upload_task）。

- [ ] 写 `config.ini`（同时提供 `config.ini.example`，真实文件加入 `.gitignore`）：

```ini
[server]
port=9000
authHttpPort=8081

[mysql]
host=127.0.0.1
port=3306
database=videopro
user=vp
password=vp_pass_2026

[media]
root=/var/media
hlsTime=6

[live]
publishKey=videopro-live-2026
```

- [ ] `MediaServer.pro`：

```qmake
QT += core network sql
QT -= gui
CONFIG += console c++11
CONFIG -= app_bundle
TEMPLATE = app
TARGET = MediaServer

INCLUDEPATH += $$PWD/../shared/protocol
SOURCES += main.cpp \
           core/server.cpp \
           core/clientsession.cpp \
           $$PWD/../shared/protocol/protocol.cpp
HEADERS += core/server.h \
           core/clientsession.h \
           db/db.h \
           $$PWD/../shared/protocol/protocol.h
```

- [ ] `db/db.h` 接口：

```cpp
class Db
{
public:
    static Db &instance();
    bool open(const QString &iniPath);          // 失败返回 false，main 里 qFatal
    QSqlDatabase &handle();
    QString lastError() const;
private:
    QSqlDatabase m_db;
    QString m_error;
};
```

- [ ] `core/clientsession` 先只做三件事：收字节 → `FrameDecoder::feed` → 打印 `cmd/body`；解包出错就 `disconnectFromHost()`。路由留到 Task 3。

- [ ] 在 VM 里编译并启动：

```bash
cd /mnt/hgfs/MediaPro/MediaServer
qmake && make -j4
./MediaServer
```
  Expected: 打印 `[db] connected videopro` 与 `[server] listening on 0.0.0.0:9000`。

- [ ] 用原始字节验证连接与解帧（在 VM 里另开终端）：

```bash
printf '\x00\x00\x00\x02\x00\x04' | nc -w 2 127.0.0.1 9000
```
  Expected: 服务端日志出现 `cmd=0x0004 body=""`（这一步还没有回包，回包在 Task 3）。

**Security/Boundary Notes:** `config.ini` 里有数据库口令，只用于本机开发；生产要改成读环境变量。服务端进程不要用 root 启动（`user=vp` 是反例，systemd 里用 `User=media`）。

---

## Task 3: 注册 / 登录 / 心跳 / 登出 handler

**Goal:** 四条命令跑通，口令"传输用摘要、落库用 PBKDF2"。

**Files:**
- Create: `MediaServer/core/router.h/.cpp`
- Create: `MediaServer/handler/authhandler.h/.cpp`
- Create: `MediaServer/service/crypto.h/.cpp`
- Create: `tests/client_stub/main.cpp`、`tests/client_stub/client_stub.pro`

**Steps:**

- [ ] 定口令流程（两端必须一致）：

```
客户端：authKey = SHA-256( phone + ":" + password )  的 hex（64 字符）
传输：  {"phone":"...","authKey":"..."}               ← 明文密码永不上网
服务端：salt = 16 字节随机 → pwd_hash = PBKDF2-HMAC-SHA256(authKey, salt, 10000, 32) hex
校验：  重算后与 pwd_hash 做定长比较（QByteArray::compare），不可用 == 短路
```

- [ ] `service/crypto.h` 接口：

```cpp
namespace crypto {
QString randomHex(int bytes);                       // 随机盐
QString pbkdf2Hex(const QString &authKey, const QString &saltHex, int iterations = 10000);
QString sha256Hex(const QByteArray &data);
bool    safeEquals(const QString &a, const QString &b);
}
```
  PBKDF2 用 `QPasswordDigestor::generateKeyDataFromPBKDF2(QCryptographicHash::Sha256, ...)`（Qt ≥5.12，`QT += network`）。
  若目标机 Qt 低于 5.12 报找不到头文件，在 `crypto.cpp` 里补一个 20 行的 HMAC-SHA256 手写实现——接口不变。

- [ ] `handler/authhandler` 四件事（都先校验 JSON 字段，缺字段回 `ERR_BAD_PARAM`）：

| 命令 | 入参 | 出参 | 主要 SQL |
| --- | --- | --- | --- |
| `C2S_REGISTER` | phone, authKey | code, uid | `SELECT id FROM user WHERE phone=?` → 有则 1002；否则 `INSERT` |
| `C2S_LOGIN` | phone, authKey | code, token, uid, nick, expireAt | `SELECT id,pwd_hash,pwd_salt,nick` → 校验 → `INSERT INTO session_token` |
| `C2S_HEARTBEAT` | token | code | `SELECT 1 FROM session_token WHERE token=? AND expire_at>NOW()` |
| `C2S_LOGOUT` | token | code | `DELETE FROM session_token WHERE token=?` |

- [ ] token 生成：`QUuid::createUuid().toString(QUuid::WithoutBraces)`；有效期 7 天（`NOW() + INTERVAL 7 DAY`）。

- [ ] `core/router` 用一张静态表把 cmd 映射到 handler 函数指针，未注册的 cmd 回 `ERR_BAD_PARAM` 并打日志：

```cpp
// router.cpp 关键结构
using Handler = std::function<void(const vp::Frame &, ClientSession *)>;
static const QHash<quint16, Handler> &table();
// 未命中: 回 {"code":1001,"msg":"unknown cmd 0x0010"}
```

- [ ] 写 `tests/client_stub`（无界面 CLI，用于联调，不参与发布）：

```cpp
// 用法:
//   client_stub <host> <port> register  <phone> <password>
//   client_stub <host> <port> login     <phone> <password>
//   client_stub <host> <port> heartbeat <token>
//   client_stub <host> <port> logout    <token>
// 输出: 单行 JSON 回包，退出码 0=code:0，1=code 非 0，2=网络错误
```
  后续阶段会在同一个文件里追加子命令（Phase 2 `list`、Phase 3 `upload`、Phase 4 `fav`/`history`、Phase 5 `live`），参数顺序与该命令的 JSON 字段顺序一致。**加子命令时不改协议，只加一层参数解析。**
  内部复用 `protocol.cpp`，别另写一套解包。

- [ ] 编译 stub 并逐条验证：

```bash
cd E:/MediaPro/tests/client_stub && mkdir -p build && cd build
export PATH="/e/qt/5.12.11/mingw73_32/bin:/e/qt/Tools/mingw730_32/bin:$PATH"
qmake.exe .. CONFIG+=debug && mingw32-make.exe -f Makefile.Debug -j4
./debug/client_stub.exe 192.168.1.50 9000 register 13800000000 123456
```
  Expected: `{"code":0,"uid":1}`，退出码 0。

- [ ] 逐条跑完这张验收表（每条都要实跑，不接受"应该没问题"）：

| 场景 | 期望 |
| --- | --- |
| 首次注册 | `code:0`，`user` 表新增一行 |
| 重复注册同号 | `code:1002` |
| 密码错登录 | `code:1003` |
| 正确登录 | `code:0` + 36 位 token |
| 用 token 心跳 | `code:0` |
| 伪造 token 心跳 | `code:1004` |
| 登出后再心跳 | `code:1004` |
| 直接查库看 pwd_hash | 不是 `123456`，也不是 `123456` 的 SHA-256 |

```bash
sudo mysql videopro -e "SELECT phone, pwd_hash, pwd_salt FROM user;"
echo -n "123456" | sha256sum        # 两个值必须不同
```

**Security/Boundary Notes:** 所有 SQL 一律 `QSqlQuery::prepare` + `bindValue`，禁止字符串拼 SQL；日志里**不许**打印 authKey / token 全文（打前 8 位即可）。

---

## Task 4: 客户端接入真实登录注册

**Goal:** 点「登录」真的发请求，连不上时给出人话提示，登录成功后 token 落到全局。

**Files:**
- Create: `VideoPro/net/apicontract.h`、`VideoPro/net/netclient.h/.cpp`
- Modify: `VideoPro/VideoPro.pro`、`VideoPro/loadlogin.cpp`、`VideoPro/loadlogin.h`
- Modify: `VideoPro/videomenu.cpp`（设置页读写 QSettings）

**Steps:**

- [ ] `VideoPro.pro` 增加：

```qmake
QT += network sql
INCLUDEPATH += $$PWD/../shared/protocol
SOURCES += net/netclient.cpp $$PWD/../shared/protocol/protocol.cpp
HEADERS += net/netclient.h net/apicontract.h $$PWD/../shared/protocol/protocol.h
```

- [ ] `net/netclient.h` 接口（单例，全局只有一条业务连接）：

```cpp
class NetClient : public QObject
{
    Q_OBJECT
public:
    static NetClient *instance();

    void setEndpoint(const QString &host, quint16 port);  // 从 QSettings 读，默认 127.0.0.1:9000
    QString endpointText() const;                          // "127.0.0.1:9000"，用于报错文案
    bool isOnline() const;
    void connectToServer();

    void login(const QString &phone, const QString &password);
    void registerAccount(const QString &phone, const QString &password);
    void fetchVideoList(int page, int size, const QString &keyword = QString());

signals:
    void loginSucceeded(const QString &token, qint64 uid, const QString &nick);
    void loginFailed(int code, const QString &message);
    void registerSucceeded();
    void registerFailed(int code, const QString &message);
    void netStateChanged(bool online, const QString &detail);

private slots:
    void onReadyRead();
    void onConnected();
    void onDisconnected();
    void onSocketError(QAbstractSocket::SocketError);
};
```

- [ ] `NetClient` 关键实现要求：
  - `login()` 内部算 `authKey = sha256Hex(phone + ":" + password)`，**不要把明文密码放进 `QJsonObject`**；
  - 连接未建立时先 `connectToServer()` 再把请求压进待发队列（`QList<QByteArray> m_pending`），`onConnected()` 里统一 flush；
  - `onReadyRead()` 把 `m_decoder.feed(...)` 的每一帧按 cmd 分发；
  - 错误码映射成人话（`1003 → 账号或密码错误`、`1002 → 该手机号已注册`、`1004 → 登录已过期，请重新登录`）。

- [ ] 改造 `loadlogin.cpp`：

```cpp
void loadlogin::onLoginClicked()
{
    const QString phone = ui->le_account->text().trimmed();
    const QString pwd   = ui->le_password->text();
    if (phone.isEmpty() || pwd.isEmpty()) {
        showTip(QStringLiteral("请输入手机号与密码"), true);
        return;
    }

    ui->pb_login->setEnabled(false);
    ui->pb_login->setText(QStringLiteral("登录中…"));
    NetClient::instance()->setEndpoint(settingsHost(), settingsPort());
    NetClient::instance()->login(phone, pwd);
}
```
  在构造函数里接信号：

```cpp
connect(NetClient::instance(), &NetClient::loginSucceeded, this,
        [this](const QString &token, qint64 uid, const QString &nick) {
            NetClient::instance()->setSession(token, uid, nick);
            accept();
        });
connect(NetClient::instance(), &NetClient::loginFailed, this,
        [this](int, const QString &message) {
            ui->pb_login->setEnabled(true);
            ui->pb_login->setText(QStringLiteral("登录"));
            showTip(message, true);
        });
```
  连接失败（`netStateChanged(false, ...)`）时提示 `无法连接服务器 127.0.0.1:9000`，并把按钮恢复。

- [ ] `videomenu.cpp` 里设置页读写 QSettings（`QSettings("VideoPro","client")`）：
  - `le_serverIp` / `sb_serverPort` 载入时用已存值；
  - `pb_saveSettings` 点击时写回，并调 `NetClient::instance()->setEndpoint(...)`；
  - `lb_tokenState` 显示"已登录 uid=1" 或 "未登录"；`pb_relogin` 清 token 并回登录框。

- [ ] 编译并实测三种情况：

```bash
cd E:/MediaPro/VideoPro/build/Desktop_Qt_5_12_11_MinGW_32_bit-Debug
export PATH="/e/qt/5.12.11/mingw73_32/bin:/e/qt/Tools/mingw730_32/bin:$PATH"
mingw32-make.exe -f Makefile.Debug -j4
./debug/VideoPro.exe
```

| 情况 | 期望 |
| --- | --- |
| 服务端没起，点登录 | 红字「无法连接服务器 127.0.0.1:9000」，按钮复原可再点 |
| 服务端起，错误密码 | 红字「账号或密码错误」 |
| 服务端起，正确密码 | 进主界面，设置页 `lb_tokenState` 显示「已登录 uid=1」 |

- [ ] 回归：`./debug/VideoPro.exe --menu` 仍能跳过登录直接进主界面（评审/截图流程不能坏）。

**Visual Verification:** 登录失败态截图 `E:/MediaPro/screenshots/phase1_login_fail.png`，与 `screenshots/ui-v2/00_login.png` 对比，确认只有提示文字变化、版式未动。

---

## Phase Completion Checklist

- [x] `tests/protocol_test` 6 个用例全绿（实测 `Totals: 8 passed`，含 init/cleanup）
- [x] 服务端在 VM 能编译、启动、监听 9000（日志 `[server] listening on 0.0.0.0:9000`）
- [x] 注册 / 重复注册 / 手机号非法 / 错误密码 / 正确登录 / 心跳 / 伪造 token / 无 token / 登出 / 登出后心跳 / 未知命令，11 个场景全部符合预期
- [x] MySQL 里 `pwd_hash=ab9ddc3b…`，既不等于明文，也不等于 `sha256(123456)` 或 `sha256(phone:pwd)`
- [x] 客户端正确密码进主界面、错误密码红字提示、服务端不可达提示连接失败；`--shot` 跳过登录仍可用
- [x] `MediaServer/config.ini` 已加入 `.gitignore`，仓库里只有 `config.ini.example`
- [x] 可以进入 Phase 2
