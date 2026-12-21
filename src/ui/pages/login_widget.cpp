#include "pad_ws_server.h"
/**
 * @file login_widget.cpp
 * @brief 扫码登录页实现（主界面放行前的门；头文件的口径与版面说明见 login_widget.h）
 *
 * 本页只做三件事：把二维码原文（或伪造 JSON）交给 ConstructionSession::startLogin()、
 * 把结果作为信号报给 frmMain、把失败原因写进 frmMain 日志（页面上不放状态文字）。
 * 不解析字段、不判合法性、不存会话——那些全在 src/business/session，界面上不存第二套规则。
 *
 * 线程与设备占用（本页存在的前提）：
 *   - 全部代码在 GUI 线程跑。QrScanDialog::scan() 是**阻塞式模态**（内部 exec），
 *     扫码期间主窗事件循环仍在，但本页不再往下走；实时解码在解码线程，
 *     结果经队列连接回来看（见 src/ui/widgets/qr_scan_dialog.cpp）。
 *   - 本页**不常驻摄像头**：设备节点只在扫码窗格打开期间被持有。停在登录页时
 *     进程的 /dev/video* 句柄数为 0（板端实测）——这是"门挡着的时候不碰摄像头"
 *     能成立的前提，也避免与智能识别页抢同一个 /dev/videoNN。
 *   - 「测试登录」与扫码走**完全同一条** startLogin(qrText) 路径，没有第二套解析分支；
 *     测试数据随包放在 assets/test/qr-login.json，路径由 RuntimePaths 统一解析。
 *     入口不上面：点左侧 IDGE 字样触发，属于隐蔽调试入口，避免无关人员登入。
 */
#include "login_widget.h"

#include "construction_session.h"
#include "qr_scan_dialog.h"
#include "runtime_paths.h"
#include "theme.h"

#include <QByteArray>
#include <QDebug>
#include <QEvent>
#include <QFile>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPushButton>
#include <QSizePolicy>
#include <QVBoxLayout>

namespace {

// 登录页按钮：无边框实心大色块，圆角 16，明确 hover/pressed。
// 所有色值走 theme::color()，亮/暗主题下前景对比都由 onColor/ONSOLID 那条口径保证。
QString loginButtonQss(const char *bg, const char *fg, const char *hover, const char *pressed)
{
    return QString(
               "QPushButton{background:%1;color:%2;border:none;border-radius:16px;"
               "font-size:%4px;font-weight:700;padding:18px 32px;}"
               "QPushButton:hover{background:%5;}"
               "QPushButton:pressed{background:%6;}")
        .arg(theme::color(bg), theme::color(fg))
        .arg(theme::FS_PAGE)
        .arg(theme::color(hover), theme::color(pressed));
}

// 右侧按钮列宽 640px ≈ 72mm，间距 32px，指肚不易误触相邻按钮。
constexpr int kActionColumnWidth = 640;
constexpr int kLoginButtonH = 96;   // 96px ≈ 10.8mm，比全站 T1 再高一点

// 登录按钮命中区：只给最小高度 + 横向 Expanding，宽度由列宽定。
void applyBigButton(QPushButton *button)
{
    button->setMinimumHeight(kLoginButtonH);
    button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    button->setCursor(Qt::PointingHandCursor);
}

} // namespace

/**
 * @brief 构造登录页：渐变底 + 左 logo + 右一颗大按钮（GUI 线程，纯建控件，不起定时器）
 *
 * 触屏精简：去掉卡片与一切边框，整页就是渐变背景 + 左侧 logo + 右侧
 * 「扫码登录 / 退出程序」两颗 96px 高、640px 宽的无边框大按钮。
 * 所有色值走 theme::color()，亮/暗主题下层次一致；不做虚拟键盘、不放摄像头预览。
 * 信号出口为 loginSucceeded / loginFailed / exitProgramRequested 三条。
 */
LoginWidget::LoginWidget(QWidget *parent) : QWidget(parent)
{
    setObjectName(QStringLiteral("loginRoot"));
    // QWidget 子类默认不画样式表背景，必须显式打开（否则亮色主题下仍是系统深色）。
    setAttribute(Qt::WA_StyledBackground, true);
    // 无卡片、无边框：整页就是渐变底 + 左侧 logo + 右侧一颗大按钮。
    setStyleSheet(
        QString("QWidget#loginRoot{background:qlineargradient(spread:pad,x1:0,y1:0,x2:1,y2:1,"
                "stop:0 %1,stop:1 %2);}"
                "QFrame#loginAccent{background:%3;border-radius:3px;}")
            .arg(theme::color(theme::BG), theme::color(theme::PANEL),
                 theme::color(theme::ACCENT)));

    auto *root = new QHBoxLayout(this);
    root->setContentsMargins(96, 80, 96, 80);
    root->setSpacing(96);

    // ── 左：仅 logo ─────────────────────────────────────────
    auto *left = new QVBoxLayout;
    left->setSpacing(28);
    left->addStretch(1);

    auto *kicker = new QLabel(QString::fromUtf8("IDGE"), this);
    kicker->setStyleSheet(theme::text(theme::ACCENT, theme::FS_PAGE, true));
    // 隐蔽调试入口：「测试登录」不给现场用，点这行品牌字样才触发（见 eventFilter）
    kicker->installEventFilter(this);
    kicker_ = kicker;
    left->addWidget(kicker);

    // 品牌标题即 logo：隔一两米能认出，56px 是落地页专用字阶，别处不要照抄。
    auto *brand = new QLabel(QString::fromUtf8("施工行为监测与分析"), this);
    brand->setStyleSheet(theme::text(theme::TEXT, 56, true));
    left->addWidget(brand);

    auto *accentLine = new QFrame(this);
    accentLine->setObjectName(QStringLiteral("loginAccent"));
    accentLine->setFixedHeight(6);
    accentLine->setMaximumWidth(180);
    left->addWidget(accentLine);
    left->addStretch(1);

    // ── 右：两颗大按钮，间距 32px ──────────────────────────
    auto *rightColumn = new QWidget(this);
    rightColumn->setFixedWidth(kActionColumnWidth);
    auto *right = new QVBoxLayout(rightColumn);
    right->setContentsMargins(0, 0, 0, 0);
    right->setSpacing(32);
    right->addStretch(1);

    scanButton_ = new QPushButton(QString::fromUtf8("扫码登录"), rightColumn);
    applyBigButton(scanButton_);
    scanButton_->setStyleSheet(
        loginButtonQss(theme::ACCENT, theme::BG, theme::SKY, theme::SKY_PRESSED));
    connect(scanButton_, &QPushButton::clicked, this, &LoginWidget::onScanClicked);
    right->addWidget(scanButton_);

    // 「退出程序」：登录前唯一的程序出口，frmMain 侧走大按钮二次确认。
    exitButton_ = new QPushButton(QString::fromUtf8("退出程序"), rightColumn);
    applyBigButton(exitButton_);
    exitButton_->setStyleSheet(
        loginButtonQss(theme::DANGER, theme::BG, theme::DANGER, theme::DANGER_PRESSED));
    connect(exitButton_, &QPushButton::clicked, this, &LoginWidget::exitProgramRequested);
    right->addWidget(exitButton_);
    right->addStretch(1);

    root->addLayout(left, 1);
    root->addWidget(rightColumn, 0);
}

/**
 * @brief 遮起来的测试登录入口：点 IDGE 字样触发
 *
 * 为什么不做成按钮：现场人员看到任何"测试"字样的按钮都会去按，结果就是绕过扫码
 * 直接登进系统。IDGE 是品牌标识，正常没人点，调试人员知道这一下就是测试登录。
 */
bool LoginWidget::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == kicker_ && event->type() == QEvent::MouseButtonRelease) {
        auto *mouse = static_cast<QMouseEvent *>(event);
        if (mouse->button() == Qt::LeftButton) {
            onTestLoginClicked();
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

/**
 * @brief 「扫码登录」：拉起全屏扫码窗格 → 解出原文 → 交 startLogin()
 *
 * QrScanDialog::scan() 是**阻塞式模态**，返回 false 有两种情况，必须分开处理：
 *   - error 为空 = 用户自己关掉了窗格（不是故障）→ 什么都不做，
 *     不发 loginFailed（发了会在 frmMain 日志里留一条"登录失败：（空）"的假事故）；
 *   - error 非空 = 真的没解出来/设备打不开 → 发 loginFailed(reason) 进日志。
 * 成功路径：startLogin 已经把会话写好（归属从这一刻起定死），这里只发信号，
 * 开流/亮导航都是 frmMain::onLoginSucceeded 的事。窗格本身解出即返回（2026-11-04：
 * 不显示码内内容、不等确认），所以"扫码 → 进主界面"中间没有第二次点击。
 * 现场口径：验扫码只认真摄像头对真码；要喂假数据请用「测试登录」（同一条 startLogin）。
 */
static bool loginOpenPlan(const QString &content, QString *error)
{
    auto &active = session::ConstructionSession::instance();
    session::ConstructionInfo info;
    if (!session::ConstructionInfo::fromQrText(content, &info, error, active.loginPolicy())) return false;
    if (active.isLoggedIn()) {
        *error = QStringLiteral("设备已有施工会话，请先退出登录");
        return false;
    }
    const int closed = pad::PadWsServer::checkoutState(info.taskId);
    if (closed != 0) {
        *error = closed > 0 ? QStringLiteral("该施工计划已销点，不能重复登录")
                            : QStringLiteral("无法核实施工计划，请检查存储服务");
        return false;
    }
    if (!pad::PadWsServer::rememberPlan(info)) {
        *error = QStringLiteral("施工计划保存失败，请检查存储服务");
        return false;
    }
    return active.startLogin(info);
}

void LoginWidget::onScanClicked()
{
    QString content;
    QString error;
    if (!QrScanDialog::scan(this, &content, &error)) {
        if (!error.isEmpty())
            emit loginFailed(error);
        return;
    }

    if (loginOpenPlan(content, &error)) {
        qInfo() << "Login succeeded by QR scan:"
                << session::ConstructionSession::instance().summary();
        emit loginSucceeded();
        return;
    }

    qWarning() << "QR scan rejected:" << error;
    emit loginFailed(error);
}

/**
 * @brief 读「测试登录」的随包载荷 assets/test/qr-login.json
 * @param jsonText [out] 文件原文；**不可为空指针**（命中时直接解引用写入）
 * @param err      [out] 失败原因，可为空指针（内部每处都判了 if (err)）
 * @return true = 已把原文写进 jsonText；false = 没读到，原因在 err 里
 *
 * 路径只由 RuntimePaths::testLoginPayloadCandidates() 给出：安装态、构建态、
 * 直接在工作区根启动三种情形各有一条，不再读 IDGE_PLAN_DIR，也不再找 plan/。
 * 失败三类提示保持原样（文件不存在 / 打不开 / 空白），现场排障仍能一眼看到试过哪些路径。
 * 中途某个候选存在却读失败就**直接返回**，不再试后面的路径——空文件/权限问题
 * 多半是人为放错位置，继续往下找只会掩盖它。
 */
bool LoginWidget::loadFakePayload(QString *jsonText, QString *err)
{
    const QStringList candidates = RuntimePaths::testLoginPayloadCandidates();
    QStringList tried;
    for (const QString &path : candidates) {
        tried << path;
        QFile file(path);
        if (!file.exists())
            continue;
        if (!file.open(QIODevice::ReadOnly)) {
            if (err) {
                *err = QString::fromUtf8("测试信息文件无法读取：%1\n(%2)")
                           .arg(path, file.errorString());
            }
            return false;
        }
        const QByteArray data = file.readAll();
        file.close();
        if (data.trimmed().isEmpty()) {
            if (err) *err = QString::fromUtf8("测试信息文件是空的：%1").arg(path);
            return false;
        }
        *jsonText = QString::fromUtf8(data);
        qInfo() << "Test login payload loaded from" << path;
        return true;
    }

    if (err) {
        *err = QString::fromUtf8("找不到随包测试登录载荷，已尝试：\n%1")
                   .arg(tried.join(QLatin1Char('\n')));
    }
    qWarning() << "Packaged test login payload not found; tried:" << tried;
    return false;
}

/**
 * @brief 「测试登录」：读伪造 JSON → 走与扫码**同一条** startLogin()
 *
 * 存在的意义是"没有真码也能验会话链路"，不是一条平行实现：解析/校验/落会话
 * 全部同一个 ConstructionSession::startLogin(qrText,&err)，所以它通过就等于扫码通过。
 * 失败一律 emit loginFailed(reason)，与扫码路径同一套出口，
 * frmMain 侧不需要区分是谁登的录（日志文案由 reason 自己带）。
 */
void LoginWidget::onTestLoginClicked()
{
    QString jsonText;
    QString error;
    if (!loadFakePayload(&jsonText, &error)) {
        qWarning() << "Test login failed:" << error;
        emit loginFailed(error);
        return;
    }

    // 与扫码**完全同一条**路径：不许有第二套解析/校验分支
    if (loginOpenPlan(jsonText, &error)) {
        qInfo() << "Login succeeded by test payload:"
                << session::ConstructionSession::instance().summary();
        emit loginSucceeded();
        return;
    }

    qWarning() << "Test login payload rejected:" << error;
    emit loginFailed(error);
}
