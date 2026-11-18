#ifndef VIDEOCARDDELEGATE_H
#define VIDEOCARDDELEGATE_H

#include <QStyledItemDelegate>

/**
 * @brief 视频卡片自绘（封面 + 两行标题 + 作者/播放量）
 *
 * 为什么不用 QWidget 当卡片：QListView 复用一个 delegate 画所有行，
 * 上千条也不会创建上千个控件；而且滚动时不用重新布局子控件。
 *
 * 代价是 QSS 管不到这里，颜色要取 ui/theme.h 里的常量。
 */
class VideoCardDelegate : public QStyledItemDelegate
{
    Q_OBJECT

public:
    /// 模型里存取的字段。加字段时只在这里加，页面用 Role 读，不写魔法数字
    enum Role
    {
        RoleTitle    = Qt::UserRole + 1,
        RoleCoverUrl = Qt::UserRole + 2,
        RoleDuration = Qt::UserRole + 3,
        RoleViews    = Qt::UserRole + 4,
        RoleAuthor   = Qt::UserRole + 5,
        RoleVid      = Qt::UserRole + 6,
        RolePixmap   = Qt::UserRole + 7,
        RoleHlsUrl   = Qt::UserRole + 8,
        RoleLive     = Qt::UserRole + 9,
        RolePreview  = Qt::UserRole + 10,   // 悬停时解码出来的当前帧
        RolePlaying  = Qt::UserRole + 11,   // 该卡片是否正在播放预览
        RoleDescription = Qt::UserRole + 12,
        RoleDownloadUrl = Qt::UserRole + 13,
        RoleCategory    = Qt::UserRole + 14,
        RoleOwnerUid    = Qt::UserRole + 15
    };

    explicit VideoCardDelegate(QObject *parent = nullptr);

    /// 传入"槽位宽度"（卡片宽 + 间距）；卡片实际绘制时会左右各让出半个间距
    void setSlotWidth(int width);
    int cardWidth() const { return m_cardWidth; }

    void paint(QPainter *painter, const QStyleOptionViewItem &option,
               const QModelIndex &index) const override;
    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override;

    static int coverHeightFor(int cardWidth);
    static int cardHeightFor(int cardWidth);

private:
    int m_slotWidth;   // QListView 给每个 item 分配的宽度（含间距）
    int m_cardWidth;   // 真正画出来的卡片宽度
};

#endif // VIDEOCARDDELEGATE_H
