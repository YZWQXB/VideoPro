#ifndef THEME_H
#define THEME_H

/**
 * @brief 自绘控件用的颜色与尺寸常量
 *
 * QSS 管不到 QStyledItemDelegate::paint 里画出来的东西，所以卡片颜色必须在这里
 * 再定义一份。改配色时**两处都要改**：resources/style.qss + 本文件。
 * 下面的值与 style.qss 的变量段一一对应。
 */
namespace theme {

// 主色
constexpr const char *kPrimary            = "#FB7299";
constexpr const char *kPrimaryHover       = "#FC8BAB";

// 文字
constexpr const char *kTextPrimary        = "#18191C";
constexpr const char *kTextSecondary      = "#61666D";
constexpr const char *kTextWeak           = "#9499A0";

// 容器
constexpr const char *kCardBg             = "#FFFFFF";
constexpr const char *kPageBg             = "#F6F7F8";
constexpr const char *kBorder             = "#E3E5E7";

// 无封面时的渐变兜底，与 style.qss 里 QLabel[cover="true"] 的起止色一致
constexpr const char *kCoverFallbackFrom  = "#FFE3EC";
constexpr const char *kCoverFallbackTo    = "#E3F2FD";

// 尺寸
constexpr int kCardRadius  = 8;
constexpr int kCoverRadius = 6;
constexpr int kCardPadding = 8;
constexpr int kTitleLines  = 2;
constexpr int kTitlePx     = 13;
constexpr int kMetaPx      = 12;
constexpr int kCardGap     = 12;
constexpr int kMinCardW    = 220;
constexpr int kMaxCardW    = 340;

} // namespace theme

#endif // THEME_H
