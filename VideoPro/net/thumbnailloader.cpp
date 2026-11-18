#include "thumbnailloader.h"

#include <QDebug>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPixmapCache>

ThumbnailLoader::ThumbnailLoader(QObject *parent) :
    QObject(parent)
{
    // 注意：finished 是 manager 发的信号，sender() 是 manager 而不是 reply，
    // 所以必须用带参数的版本把 reply 传进来（老代码用 sender() 取 reply，永远拿不到）。
    connect(&m_manager, &QNetworkAccessManager::finished,
            this, &ThumbnailLoader::onFinished);
}

void ThumbnailLoader::request(const QString &url)
{
    if (url.isEmpty())
        return;

    QPixmap cached;
    if (QPixmapCache::find(url, &cached))
    {
        emit ready(url, cached);
        return;
    }

    if (m_inFlight.contains(url))
        return;
    m_inFlight.insert(url);

    QNetworkRequest req{QUrl(url)};
    // 服务端将来换 CDN/重定向时不用改代码
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);
    m_manager.get(req);
}

void ThumbnailLoader::onFinished(QNetworkReply *reply)
{
    if (reply == nullptr)
        return;

    const QString url = reply->url().toString();
    m_inFlight.remove(url);

    QPixmap pixmap;
    if (reply->error() == QNetworkReply::NoError)
    {
        if (pixmap.loadFromData(reply->readAll()))
            QPixmapCache::insert(url, pixmap);
        else
            qWarning("[thumb] decode failed: %s", qPrintable(url));
    }
    else
    {
        qWarning("[thumb] download failed: %s (%s)",
                 qPrintable(url), qPrintable(reply->errorString()));
    }

    // 失败也发信号：delegate 据此清掉"加载中"，改为画渐变
    emit ready(url, pixmap);
    reply->deleteLater();
}
