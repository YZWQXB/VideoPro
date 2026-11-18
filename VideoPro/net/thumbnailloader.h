#ifndef THUMBNAILLOADER_H
#define THUMBNAILLOADER_H

#include <QNetworkAccessManager>
#include <QObject>
#include <QPixmap>
#include <QSet>
#include <QString>

/**
 * @brief 封面异步下载 + 内存缓存
 *
 * 列表滚动时同一张封面会被反复请求，这里用 QPixmapCache 挡住重复下载，
 * 并用 m_inFlight 防止同一 URL 在下载中又被排一次队。
 * 下载失败不重试：delegate 会画渐变兜底，不值得为一个封面拖慢整屏。
 */
class QNetworkReply;

class ThumbnailLoader : public QObject
{
    Q_OBJECT

public:
    explicit ThumbnailLoader(QObject *parent = nullptr);

    /// 命中缓存会同步发 ready（调用方应把它当普通信号处理，不要假设异步）
    void request(const QString &url);

signals:
    void ready(const QString &url, const QPixmap &pixmap);

private slots:
    void onFinished(QNetworkReply *reply);

private:
    QNetworkAccessManager m_manager;
    QSet<QString>         m_inFlight;
};

#endif // THUMBNAILLOADER_H
