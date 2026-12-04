#ifndef VP_PROTOCOL_H
#define VP_PROTOCOL_H

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QtGlobal>

// 客户端与 MediaServer 共用的分帧协议。
// 这里只允许依赖 QtCore：两端编同一份源码，一旦混进 QWidget/网络类型，
// 服务端（无 GUI）就编不过，协议也就没法保证逐字节一致。
namespace vp {

// 单帧上限 2 MiB：要容得下"1 MiB 上传分片 + JSON 头"，
// 同时它是防内存炸弹的第一道闸——超限必须报错断开，不能继续等。
constexpr quint32 kMaxFrameBytes = 2 * 1024 * 1024;

// 4 字节长度 + 2 字节命令；所有偏移都从这里算，避免各处散落魔数
constexpr int kHeaderBytes = 6;

enum Cmd : quint16 {
    C2S_REGISTER       = 0x0001,
    C2S_LOGIN          = 0x0002,
    C2S_LOGOUT         = 0x0003,
    C2S_HEARTBEAT      = 0x0004,
    C2S_PUSH_TICKET    = 0x0005,   // 换一张一次性推流凭证（登录时已下发一张）
    C2S_VIDEO_LIST     = 0x0010,
    C2S_VIDEO_DETAIL   = 0x0011,
    C2S_FAV_TOGGLE     = 0x0020,
    C2S_FAV_LIST       = 0x0021,
    C2S_HISTORY_REPORT = 0x0030,
    C2S_HISTORY_LIST   = 0x0031,
    C2S_HISTORY_DELETE = 0x0032,   // 删除一条(vid>0) 或清空(vid=0) 观看历史
    C2S_VIDEO_UPDATE   = 0x0043,   // 编辑：标题/分类/描述/上下架
    C2S_VIDEO_DELETE   = 0x0044,   // 删除：连文件一起清
    C2S_VIDEO_RETRY    = 0x0045,   // 重试转码：失败任务重新入队
    C2S_VIEW_REPORT    = 0x0046,   // 播放开始：观看次数 +1（5 分钟内同人同片去重）
    C2S_UPLOAD_INIT    = 0x0040,
    C2S_UPLOAD_CHUNK   = 0x0041,
    C2S_UPLOAD_FINISH  = 0x0042,
    C2S_LIVE_LIST      = 0x0050,
    C2S_LIVE_JOIN      = 0x0051,   // 进入直播间：观看人数 +1（同一 uid 幂等）
    C2S_LIVE_LEAVE     = 0x0052,   // 离开直播间：观看人数 -1
    C2S_RECOMMEND      = 0x0060,

    // 响应码 = 请求码 | 0x8000，两端靠这一位区分方向，不必再查表
    S2C_REGISTER       = 0x8001,
    S2C_LOGIN          = 0x8002,
    S2C_LOGOUT         = 0x8003,
    S2C_HEARTBEAT      = 0x8004,
    S2C_PUSH_TICKET    = 0x8005,
    S2C_VIDEO_LIST     = 0x8010,
    S2C_VIDEO_DETAIL   = 0x8011,
    S2C_FAV_TOGGLE     = 0x8020,
    S2C_FAV_LIST       = 0x8021,
    S2C_HISTORY_REPORT = 0x8030,
    S2C_HISTORY_LIST   = 0x8031,
    S2C_HISTORY_DELETE = 0x8032,
    S2C_VIDEO_UPDATE   = 0x8043,
    S2C_VIDEO_DELETE   = 0x8044,
    S2C_VIDEO_RETRY    = 0x8045,
    S2C_VIEW_REPORT    = 0x8046,
    S2C_UPLOAD_INIT    = 0x8040,
    S2C_UPLOAD_CHUNK   = 0x8041,
    S2C_UPLOAD_FINISH  = 0x8042,
    S2C_LIVE_LIST      = 0x8050,
    S2C_LIVE_JOIN      = 0x8051,
    S2C_LIVE_LEAVE     = 0x8052,
    S2C_RECOMMEND      = 0x8060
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

// 把 JSON 对象打成完整帧
QByteArray encodeFrame(quint16 cmd, const QJsonObject &body);

// 打原始帧：上传分片用，body 里已经是"JSON 头\n二进制"，
// 不能再当 JSON 走一遍 toJson，否则二进制段会被破坏
QByteArray encodeRawFrame(quint16 cmd, const QByteArray &body);

// 增量解包器：一次 readyRead 可能只有半个帧，也可能两三帧粘在一起
class FrameDecoder
{
public:
    // 追加字节，返回本次能完整解出的帧；遇到非法长度置错误并清空缓冲
    QList<Frame> feed(const QByteArray &bytes);

    bool    hasError() const;
    QString errorString() const;
    void    reset();

private:
    QByteArray m_buf;    // 尚未消费的字节（可能含半包）
    QString    m_error;
};

} // namespace vp

#endif // VP_PROTOCOL_H
