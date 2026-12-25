#ifndef URLHELPER_H
#define URLHELPER_H

#include <QString>

/// 库里存相对路径，对外拼完整地址。
/// 视频流用 publicBase（https，FFmpeg 自带 TLS）；
/// 封面用 coverBase（Qt 5.12 Windows 版无 OpenSSL，https 会下载失败）。
QString mediaUrl(const QString &path);
QString coverUrl(const QString &path);
/// publicBase（已去末尾斜杠）。走配置缓存，别在请求里直接 configValue()
QString publicBase();

#endif // URLHELPER_H
