#ifndef APICONTRACT_H
#define APICONTRACT_H

#include <QList>
#include <QMetaType>
#include <QString>

/**
 * @brief 客户端侧的接口数据结构
 *
 * JSON 的拆装集中放在 NetClient 里，页面只面对这些结构，
 * 避免每接一个页面就写一遍 object.value("...")。
 */
namespace vp {

struct UserInfo
{
    qint64  uid   = 0;
    QString nick;
    QString token;

    // 一次性推流凭证（登录时由服务端下发，用掉后调 C2S_PUSH_TICKET 换新）
    QString pushStream;
    QString pushToken;
    QString pushUrl;        // rtmps://host:1936/live/<stream>?token=<token>
    QString pushExpireAt;   // yyyy-MM-dd HH:mm:ss
};

struct VideoItem
{
    qint64  id       = 0;
    QString title;
    QString cover;        // 完整 http 地址，可能为空
    QString category;     // animation / knowledge / music / game / tech / entertainment / tv
    QString description;  // 简介（后端 description 字段）
    QString downloadUrl;  // 源文件下载地址，可能为空
    int     duration = 0; // 秒；0 表示直播型内容，不显示时长角标
    int     views    = 0;
    QString author;
    QString hlsUrl;       // 完整播放地址，可能为空
    QString createdAt;
    int     position = 0;   // 历史列表专用：上次看到第几秒
    bool    live     = false;   // 直播中（Phase 5 用）
    int     status   = 1;       // 0 待转码 1 可播放 2 转码失败
    qint64  ownerUid = 0;       // 上传者 uid，用于判断能否编辑/删除
};

typedef QList<VideoItem> VideoList;

} // namespace vp

Q_DECLARE_METATYPE(vp::UserInfo)
Q_DECLARE_METATYPE(vp::VideoItem)

#endif // APICONTRACT_H
