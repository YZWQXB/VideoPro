#include "loadlogin.h"
#include "ui_loadlogin.h"

#include "net/netclient.h"

#include <QPushButton>
#include <QRegularExpression>
#include <QStyle>

namespace {

// 动态属性变化后需要重新走一遍样式计算，否则 QSS 里的 [state="..."] 不生效
void repolish(QWidget *w)
{
    if (w == nullptr)
        return;
    w->style()->unpolish(w);
    w->style()->polish(w);
    w->update();
}

} // namespace

/**
 * 登录 / 注册界面实现
 * ---------------------------------------------------------------------------
 * 分工：
 *   - .ui        只描述控件与布局，不写任何样式；
 *   - style.qss  统一描述配色、圆角、hover / focus / checked 等状态；
 *   - 本文件      只管交互：页签切换、把输入交给 NetClient、把结果翻译成一行提示。
 * 真正的账号校验在服务端（VM 上的 videopro），这里不做"密码对不对"的判断。
 */
loadlogin::loadlogin(QWidget *parent) :
    QDialog(parent),
    ui(new Ui::loadlogin)
{
    ui->setupUi(this);
    setWindowFlags(windowFlags() | Qt::WindowMinMaxButtonsHint
                   | Qt::WindowCloseButtonHint | Qt::WindowSystemMenuHint);

    ui->st_pages->setCurrentIndex(0);
    ui->lb_tip->clear();
    ui->le_account->setFocus();

    // 页签：两个按钮同父容器 + autoExclusive，点击后切页并清掉上一次提示
    connect(ui->pb_tabLogin, &QPushButton::clicked, this, [this]() { onTabClicked(0); });
    connect(ui->pb_tabRegister, &QPushButton::clicked, this, [this]() { onTabClicked(1); });

    connect(ui->pb_login, &QPushButton::clicked, this, &loadlogin::onLoginClicked);
    connect(ui->pb_register, &QPushButton::clicked, this, &loadlogin::onRegisterClicked);

    // 回车即提交，符合桌面端习惯
    connect(ui->le_account, &QLineEdit::returnPressed, this, &loadlogin::onLoginClicked);
    connect(ui->le_password, &QLineEdit::returnPressed, this, &loadlogin::onLoginClicked);
    connect(ui->le_regConfirm, &QLineEdit::returnPressed, this, &loadlogin::onRegisterClicked);

    // 输入即清掉上一次的提示
    const auto clears = [this]() {
        ui->lb_tip->clear();
        repolish(ui->lb_tip);
    };
    connect(ui->le_account, &QLineEdit::textEdited, this, clears);
    connect(ui->le_password, &QLineEdit::textEdited, this, clears);
    connect(ui->le_regAccount, &QLineEdit::textEdited, this, clears);
    connect(ui->le_regPassword, &QLineEdit::textEdited, this, clears);
    connect(ui->le_regConfirm, &QLineEdit::textEdited, this, clears);

    // ---- 服务端回包 ----
    NetClient *net = NetClient::instance();

    connect(net, &NetClient::loginSucceeded, this, [this](const vp::UserInfo &user) {
        setBusy(false);
        qInfo("[login] ok uid=%lld nick=%s",
              static_cast<long long>(user.uid), qPrintable(user.nick));
        accept();
    });

    connect(net, &NetClient::loginFailed, this, [this](int, const QString &message) {
        setBusy(false);
        showTip(message, true);
    });

    connect(net, &NetClient::registerSucceeded, this, [this](qint64) {
        setBusy(false);
        // 注册成功：回登录页并预填手机号，只留下一条绿色提示
        ui->le_account->setText(m_pendingPhone);
        ui->le_password->clear();
        ui->le_regPassword->clear();
        ui->le_regConfirm->clear();
        m_pendingPhone.clear();
        onTabClicked(0);
        showTip(QStringLiteral("注册成功，请登录"), false);
    });

    connect(net, &NetClient::registerFailed, this, [this](int, const QString &message) {
        setBusy(false);
        showTip(message, true);
    });

    // 连不上时请求不会有回包，必须靠这条把按钮恢复，否则界面会一直卡在"登录中…"
    connect(net, &NetClient::netStateChanged, this, [this](bool online, const QString &detail) {
        if (online)
            return;
        setBusy(false);
        if (ui->st_pages->currentIndex() == 0 || !ui->pb_register->isEnabled())
            showTip(detail, true);
    });

    ui->pb_login->setDefault(true);
}

loadlogin::~loadlogin()
{
    delete ui;
}

bool loadlogin::isValidPhone(const QString &phone)
{
    static const QRegularExpression re(QStringLiteral("^1[3-9]\\d{9}$"));
    return re.match(phone).hasMatch();
}

void loadlogin::showPage(int page)
{
    onTabClicked(page == 0 ? 0 : 1);
}

void loadlogin::onTabClicked(int page)
{
    ui->st_pages->setCurrentIndex(page);
    ui->pb_tabLogin->setChecked(page == 0);
    ui->pb_tabRegister->setChecked(page == 1);
    ui->lb_tip->clear();
    repolish(ui->lb_tip);

    if (page == 0)
        ui->le_account->setFocus();
    else
        ui->le_regAccount->setFocus();
}

void loadlogin::setBusy(bool busy, const QString &text)
{
    const bool onLogin = (ui->st_pages->currentIndex() == 0);
    QPushButton *primary = onLogin ? ui->pb_login : ui->pb_register;

    primary->setEnabled(!busy);
    primary->setText(busy && !text.isEmpty()
                     ? text
                     : (onLogin ? QStringLiteral("登录") : QStringLiteral("注册")));

    ui->pb_tabLogin->setEnabled(!busy);
    ui->pb_tabRegister->setEnabled(!busy);
}

void loadlogin::onLoginClicked()
{
    const QString phone = ui->le_account->text().trimmed();
    const QString pwd = ui->le_password->text();

    if (phone.isEmpty() || pwd.isEmpty())
    {
        showTip(QStringLiteral("请输入手机号与密码"), true);
        return;
    }

    setBusy(true, QStringLiteral("登录中…"));
    ui->lb_tip->clear();
    repolish(ui->lb_tip);

    NetClient::instance()->login(phone, pwd);
}

void loadlogin::onRegisterClicked()
{
    const QString phone = ui->le_regAccount->text().trimmed();
    const QString nick = ui->le_regNick->text().trimmed();
    const QString pwd = ui->le_regPassword->text();
    const QString confirm = ui->le_regConfirm->text();

    // 只拦"明显发不出去"的情况，其余交给服务端
    if (phone.isEmpty())
    {
        showTip(QStringLiteral("请输入手机号"), true);
        ui->le_regAccount->setFocus();
        return;
    }
    if (!isValidPhone(phone))
    {
        showTip(QStringLiteral("手机号格式不正确"), true);
        ui->le_regAccount->setFocus();
        return;
    }
    // 用户名就是用户自定义的 ID：2-16 个字符，不允许纯空白
    if (nick.size() < 2 || nick.size() > 16)
    {
        showTip(QStringLiteral("用户名需 2-16 个字符"), true);
        ui->le_regNick->setFocus();
        return;
    }
    if (pwd.isEmpty())
    {
        showTip(QStringLiteral("请输入密码"), true);
        ui->le_regPassword->setFocus();
        return;
    }
    if (pwd != confirm)
    {
        showTip(QStringLiteral("两次输入的密码不一致"), true);
        ui->le_regConfirm->setFocus();
        ui->le_regConfirm->clear();
        return;
    }

    m_pendingPhone = phone;
    setBusy(true, QStringLiteral("注册中…"));
    ui->lb_tip->clear();
    repolish(ui->lb_tip);

    NetClient::instance()->registerAccount(phone, pwd, nick);
}

void loadlogin::showTip(const QString &msg, bool isError)
{
    ui->lb_tip->setProperty("state", isError ? QStringLiteral("error") : QStringLiteral("success"));
    ui->lb_tip->setText(msg);
    repolish(ui->lb_tip);
}
