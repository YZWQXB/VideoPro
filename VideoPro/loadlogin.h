#ifndef LOADLOGIN_H
#define LOADLOGIN_H

#include <QDialog>
#include <QString>

namespace Ui {
class loadlogin;
}

/**
 * @brief 登录 / 注册界面
 *
 * 界面仍然保持"简洁风"：品牌 + 页签 + 输入框 + 主按钮 + 一行提示。
 * 校验只在客户端做"能不能发出去"这一层（非空、手机号格式、两次密码一致），
 * 账号是否存在、密码是否正确一律由服务端判定，避免两边规则各写一套。
 *
 * 请求期间按钮置灰并改文案，防止连点产生多个登录请求。
 */
class loadlogin : public QDialog
{
    Q_OBJECT

public:
    explicit loadlogin(QWidget *parent = nullptr);
    ~loadlogin();

    /// 切到指定页（0 登录 / 1 注册），供评审截图与外部流程复用
    void showPage(int page);

private slots:
    void onTabClicked(int page);
    void onLoginClicked();
    void onRegisterClicked();

private:
    void showTip(const QString &msg, bool isError);
    /// busy 时禁用页签与主按钮，并把按钮文案换成"登录中…"
    void setBusy(bool busy, const QString &text = QString());
    static bool isValidPhone(const QString &phone);

    Ui::loadlogin *ui;
    QString        m_pendingPhone;   // 注册成功后回填到登录页
};

#endif // LOADLOGIN_H
