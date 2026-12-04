#include "videocarddelegate.h"
#include "theme.h"

#include <QFontMetrics>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>

namespace {

/// 两行标题：第一行按宽度硬切，第二行用省略号收尾
void paintTwoLineTitle(QPainter *painter, const QRect &rect,
                       const QString &text, const QFont &font, const QColor &color)
{
    QFontMetrics fm(font);
    const int lineHeight = fm.height();

    painter->setFont(font);
    painter->setPen(color);

    // 先按"两行容量"截断整体，再切第一行，避免第二行只剩一个字
    const QString limited = fm.elidedText(text, Qt::ElideRight, rect.width() * 2);

    int cut = 0;
    int used = 0;
    while (cut < limited.size())
    {
        const int w = fm.horizontalAdvance(limited.at(cut));
        if (used + w > rect.width())
            break;
        used += w;
        ++cut;
    }

    const QString first = limited.left(cut);
    const QString second = limited.mid(cut);

    painter->drawText(QRect(rect.left(), rect.top(), rect.width(), lineHeight),
                      Qt::AlignLeft | Qt::AlignVCenter, first);

    if (!second.isEmpty())
    {
        painter->drawText(QRect(rect.left(), rect.top() + lineHeight, rect.width(), lineHeight),
                          Qt::AlignLeft | Qt::AlignVCenter,
                          fm.elidedText(second, Qt::ElideRight, rect.width()));
    }
}

QString durationText(int seconds)
{
    if (seconds <= 0)
        return QString();
    if (seconds >= 3600)
        return QStringLiteral("%1:%2:%3")
                .arg(seconds / 3600)
                .arg((seconds / 60) % 60, 2, 10, QLatin1Char('0'))
                .arg(seconds % 60, 2, 10, QLatin1Char('0'));
    return QStringLiteral("%1:%2")
            .arg(seconds / 60)
            .arg(seconds % 60, 2, 10, QLatin1Char('0'));
}

QString viewsText(int views)
{
    if (views >= 10000)
        return QStringLiteral("%1.%2 万").arg(views / 10000).arg((views % 10000) / 1000);
    return QString::number(views);
}

} // namespace

VideoCardDelegate::VideoCardDelegate(QObject *parent) :
    QStyledItemDelegate(parent),
    m_slotWidth(theme::kMinCardW),
    m_cardWidth(theme::kMinCardW)
{
}

void VideoCardDelegate::setSlotWidth(int slotWidth)
{
    m_slotWidth = qMax(theme::kMinCardW + theme::kCardGap,
                       slotWidth - theme::kCardGap);
    m_slotWidth = slotWidth;
    m_cardWidth = qMax(80, slotWidth - theme::kCardGap);
}

int VideoCardDelegate::coverHeightFor(int cardWidth)
{
    // 封面正好 16:9；卡片内左右各留一个 padding
    const int inner = qMax(80, cardWidth - 2 * theme::kCardPadding);
    return qMax(110, inner * 9 / 16);
}

int VideoCardDelegate::cardHeightFor(int cardWidth)
{
    const QFont titleFont(QStringLiteral("Microsoft YaHei"), -1, QFont::Normal);
    const int lineHeight = QFontMetrics(titleFont).height();
    const int metaHeight = lineHeight - 2;   // 12px 比正文略矮
    return theme::kCardPadding * 2          // 上下内边距
            + coverHeightFor(cardWidth)
            + 8                              // 封面与标题的间距
            + lineHeight * theme::kTitleLines
            + metaHeight;
}

QSize VideoCardDelegate::sizeHint(const QStyleOptionViewItem &option,
                                  const QModelIndex &index) const
{
    Q_UNUSED(option)
    Q_UNUSED(index)
    // 宽度用槽位值：QListView 用 sizeHint 决定换行，槽位里已经包含间距
    return QSize(m_slotWidth, cardHeightFor(m_cardWidth) + theme::kCardGap);
}

void VideoCardDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option,
                              const QModelIndex &index) const
{
    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, true);
    painter->setRenderHint(QPainter::TextAntialiasing, true);

    const int cardWidth = m_cardWidth > 0 ? m_cardWidth : option.rect.width();
    const QRect card(option.rect.left(), option.rect.top(),
                     cardWidth, cardHeightFor(cardWidth));
    const bool hovered = (option.state & QStyle::State_MouseOver) != 0;

    // 1) 白底圆角
    painter->setPen(Qt::NoPen);
    painter->setBrush(QColor(theme::kCardBg));
    painter->drawRoundedRect(card, theme::kCardRadius, theme::kCardRadius);

    // 2) hover 时才描边，避免所有卡片都带框显得很重
    if (hovered)
    {
        painter->setBrush(Qt::NoBrush);
        painter->setPen(QPen(QColor(theme::kPrimary), 1));
        painter->drawRoundedRect(card.adjusted(0, 0, -1, -1),
                                 theme::kCardRadius, theme::kCardRadius);
    }

    // 3) 封面
    const int coverHeight = coverHeightFor(cardWidth);
    const QRect coverRect(card.left() + theme::kCardPadding,
                          card.top() + theme::kCardPadding,
                          card.width() - 2 * theme::kCardPadding,
                          coverHeight);

    QPainterPath coverPath;
    coverPath.addRoundedRect(coverRect, theme::kCoverRadius, theme::kCoverRadius);

    painter->save();
    painter->setClipPath(coverPath);

    const QPixmap pixmap = index.data(RolePixmap).value<QPixmap>();
    // 悬停播放时优先画解码出来的实时帧，移开鼠标后 RolePlaying 变 false，自动退回缩略图
    const bool playing = index.data(RolePlaying).toBool();
    const QPixmap preview = playing ? index.data(RolePreview).value<QPixmap>() : QPixmap();
    const QPixmap frame = preview.isNull() ? pixmap : preview;

    if (!frame.isNull())
    {
        // 等比放大后居中裁切，保证不出现白边也不变形
        const QPixmap scaled = frame.scaled(coverRect.size(),
                                            Qt::KeepAspectRatioByExpanding,
                                            Qt::SmoothTransformation);
        const QRect source((scaled.width() - coverRect.width()) / 2,
                           (scaled.height() - coverRect.height()) / 2,
                           coverRect.width(), coverRect.height());
        painter->drawPixmap(coverRect, scaled, source);
    }
    else
    {
        QLinearGradient gradient(coverRect.topLeft(), coverRect.bottomRight());
        gradient.setColorAt(0, QColor(theme::kCoverFallbackFrom));
        gradient.setColorAt(1, QColor(theme::kCoverFallbackTo));
        painter->fillRect(coverRect, gradient);
    }
    painter->restore();

    // 4) 角标：直播优先于时长（直播没有总时长）
    const bool isLive = index.data(RoleLive).toBool();
    if (isLive)
    {
        const QRect badge(coverRect.left() + 6, coverRect.top() + 6, 50, 20);
        painter->setPen(Qt::NoPen);
        painter->setBrush(QColor(theme::kPrimary));
        painter->drawRoundedRect(badge, 4, 4);

        QFont badgeFont = option.font;
        badgeFont.setPixelSize(11);
        painter->setFont(badgeFont);
        painter->setPen(Qt::white);
        painter->drawText(badge, Qt::AlignCenter, QStringLiteral("直播中"));
    }
    else
    {
        const QString duration = durationText(index.data(RoleDuration).toInt());
        if (!duration.isEmpty())
        {
            QFont badgeFont = option.font;
            badgeFont.setPixelSize(11);
            const QFontMetrics fm(badgeFont);
            const int badgeWidth = fm.horizontalAdvance(duration) + 10;
            const QRect badge(coverRect.right() - badgeWidth - 6,
                              coverRect.bottom() - 24, badgeWidth, 18);

            painter->setPen(Qt::NoPen);
            painter->setBrush(QColor(0, 0, 0, 150));
            painter->drawRoundedRect(badge, 3, 3);

            painter->setFont(badgeFont);
            painter->setPen(Qt::white);
            painter->drawText(badge, Qt::AlignCenter, duration);
        }
    }

    // 4.5) 悬停预览角标（放右上角，避开左上角的「直播中」）
    if (playing && !preview.isNull())
    {
        QFont badgeFont = option.font;
        badgeFont.setPixelSize(11);
        const QFontMetrics fm(badgeFont);
        const int badgeWidth = fm.horizontalAdvance(QStringLiteral("预览中")) + 12;
        const QRect badge(coverRect.right() - badgeWidth - 6, coverRect.top() + 6, badgeWidth, 20);

        painter->setPen(Qt::NoPen);
        painter->setBrush(QColor(theme::kPrimary));
        painter->drawRoundedRect(badge, 4, 4);

        painter->setFont(badgeFont);
        painter->setPen(Qt::white);
        painter->drawText(badge, Qt::AlignCenter, QStringLiteral("预览中"));
    }

    // 5) 标题
    QFont titleFont = option.font;
    titleFont.setPixelSize(theme::kTitlePx);
    titleFont.setBold(false);

    const QRect titleRect(card.left() + theme::kCardPadding,
                          coverRect.bottom() + 8,
                          card.width() - 2 * theme::kCardPadding,
                          QFontMetrics(titleFont).height() * theme::kTitleLines);

    paintTwoLineTitle(painter, titleRect,
                      index.data(RoleTitle).toString(),
                      titleFont, QColor(theme::kTextPrimary));

    // 6) 作者 · 播放量
    QFont metaFont = option.font;
    metaFont.setPixelSize(theme::kMetaPx);
    painter->setFont(metaFont);
    painter->setPen(QColor(theme::kTextSecondary));

    const int views = index.data(RoleViews).toInt();
    const QString author = index.data(RoleAuthor).toString();
    // 直播卡片显示"主播 · N 人观看"，点播卡片只显示播放次数
    const QString meta = index.data(RoleLive).toBool()
            ? QStringLiteral("%1 · %2 人观看").arg(author.isEmpty() ? QStringLiteral("主播") : author,
                                                   QString::number(views))
            : QStringLiteral("%1 次播放").arg(viewsText(views));

    const QRect metaRect(titleRect.left(), titleRect.bottom(),
                         titleRect.width(), QFontMetrics(metaFont).height());
    painter->drawText(metaRect, Qt::AlignLeft | Qt::AlignVCenter,
                      QFontMetrics(metaFont).elidedText(meta, Qt::ElideRight, metaRect.width()));

    painter->restore();
}
