/**
 * @file login_widget.cpp
 * @brief 扫码登录页实现（主界面放行前的门；头文件的口径与版面说明见 login_widget.h）
 *
 * 本页只做三件事：把二维码原文（或伪造 JSON）交给 ConstructionSession::startLogin()、
 * 把结果作为信号报给 frmMain、把失败原因同时写进日志与本页状态行。
 * 不解析字段、不判合法性、不存会话——那些全在 src/biz/session，界面上不存第二套规则。
 *
 * 线程与设备占用（本页存在的前提）：
 *   - 全部代码在 GUI 线程跑。QrScanDialog::scan() 是**阻塞式模态**（内部 exec），
 *     扫码期间主窗事件循环仍在，但本页不再往下走；实时解码在解码线程，
 *     结果经队列连接回来看（见 src/ui/widgets/qr_scan_dialog.cpp）。
 *   - 本页**不常驻摄像头**：设备节点只在扫码窗格打开期间被持有。停在登录页时
 *     进程的 /dev/video* 句柄数为 0（板端实测）——这是"门挡着的时候不碰摄像头"
 *     能成立的前提，也避免与智能识别页抢同一个 /dev/videoNN。
 *   - 「测试登录」与扫码走**完全同一条** startLogin(qrText) 路径，没有第二套解析分支；
 *     测试数据（plan/construction_qr.json）不进仓，多候选路径的找法见 loadFakePayload。
 *     入口不上面：点左侧 IDGE 字样触发，属于隐蔽调试入口，避免无关人员登入。
 */
#include "login_widget.h"

#include "construction_session.h"
#include "qr_scan_dialog.h"
#include "theme.h"

#include <QByteArray>
#include <QDebug>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPushButton>
#include <QSizePolicy>
#include <QVBoxLayout>

namespace {

// 登录页按钮统一走当前主题色：theme::color() 把 dark 令牌映射成亮/暗主题实色。
// 之前直接把 theme::BG/ACCENT 原样写进 QSS，默认亮色下按钮文字仍是暗色背景色，
// 整页看起来就是一块黑。按钮风格与全站一致：圆角卡片、1px 边框、明确 hover/pressed。
QString loginButtonQss(const char *bg, const char *fg, const char *hover, const char *pressed)
{
    return QString(
               "QPushButton{background:%1;color:%2;border:1px solid %3;border-radius:12px;"
               "font-size:%4px;font-weight:700;padding:14px 24px;}"
               "QPushButton:hover{background:%5;border-color:%1;}"
               "QPushButton:pressed{background:%6;}")
        .arg(theme::color(bg), theme::color(fg), theme::color(theme::BORDER))
        .arg(theme::FS_CARD)
        .arg(theme::color(hover), theme::color(pressed));
}

// T1 档总高 82px ≈ 9.2mm，戴手套按得到。只给最小高度 + 横向 Expanding：
// 宽度由列宽定，写死会和列宽互相顶；高度用 minimum，QSS padding 才不会截字。
void applyBigButton(QPushButton *button)
{
    button->setMinimumHeight(theme::TOUCH_MAIN_H);
    button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    button->setCursor(Qt::PointingHandCursor);
}

// 右侧操作卡片宽度：520px 在 1920 宽下与左侧品牌卡约 1:2，按钮文字不挤。
constexpr int kActionCardWidth = 520;
constexpr int kCardMinHeight = 560;

} // namespace

/**
 * @brief 构造登录页：左品牌卡 + 右操作卡（GUI 线程，纯建控件，不起定时器）
 *
 * 2026-11-27 整体重做：默认亮色下旧版整页发黑，原因是背景/按钮直接写死 dark 令牌
 * 而没有过 theme::color()，且 frmMain 又覆盖了一层纯色背景。现在本页自己持有
 * 渐变背景与两张卡片，所有色值走主题令牌，亮/暗主题下层次一致：
 *   左卡：设备身份（IDGE / 品牌 / 副标题 / 强调线）+ 现场状态行；
 *   右卡：开始作业标题 + 扫码指引 + 两颗 T1 大按钮 + 登录门禁说明。
 * 信号出口仍是 loginSucceeded / loginFailed / exitProgramRequested 三条。
 * 刻意不做的事：不放常驻摄像头预览（会一直占着 /dev/videoNN，见文件头）。
 */
LoginWidget::LoginWidget(QWidget *parent) : QWidget(parent)
{
    setObjectName(QStringLiteral("loginRoot"));
    // QWidget 子类默认不画样式表背景，必须显式打开（否则亮色主题下仍是系统深色）。
    setAttribute(Qt::WA_StyledBackground, true);
    setStyleSheet(
        QString("QWidget#loginRoot{background:qlineargradient(spread:pad,x1:0,y1:0,x2:1,y2:1,"
                "stop:0 %1,stop:1 %2);}"
                "QFrame#loginCard{background:%2;border:1px solid %3;border-radius:16px;}"
                "QFrame#loginAccent{background:%4;border-radius:3px;}"
                "QFrame#loginDivider{background:%3;}")
            .arg(theme::color(theme::BG), theme::color(theme::PANEL),
                 theme::color(theme::BORDER), theme::color(theme::ACCENT)));

    auto *root = new QHBoxLayout(this);
    root->setContentsMargins(64, 48, 64, 48);
    root->setSpacing(48);

    // ── 左卡：设备身份 + 现场状态 ───────────────────────────
    auto *brandCard = new QFrame(this);
    brandCard->setObjectName(QStringLiteral("loginCard"));
    brandCard->setMinimumHeight(kCardMinHeight);
    auto *left = new QVBoxLayout(brandCard);
    left->setContentsMargins(56, 48, 56, 48);
    left->setSpacing(16);
    left->addStretch(1);

    auto *kicker = new QLabel(QString::fromUtf8("IDGE · 边缘安全终端"), brandCard);
    kicker->setStyleSheet(theme::text(theme::ACCENT, theme::FS_CARD, true));
    // 隐蔽调试入口：「测试登录」不给现场用，点这行品牌字样才触发（见 eventFilter）
    kicker->installEventFilter(this);
    kicker_ = kicker;
    left->addWidget(kicker);

    // 品牌标题要隔一两米能认出，52px 是落地页专用字阶，别处不要照抄。
    auto *brand = new QLabel(QString::fromUtf8("施工行为监测与分析"), brandCard);
    brand->setStyleSheet(theme::text(theme::TEXT, 52, true));
    left->addWidget(brand);

    auto *subtitle = new QLabel(QString::fromUtf8("施工现场安全行为识别与预警"), brandCard);
    subtitle->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_CARD));
    left->addWidget(subtitle);

    auto *accentLine = new QFrame(brandCard);
    accentLine->setObjectName(QStringLiteral("loginAccent"));
    accentLine->setFixedHeight(6);
    accentLine->setMaximumWidth(160);
    left->addWidget(accentLine);
    left->addSpacing(18);

    auto *statusCaption = new QLabel(QString::fromUtf8("当前状态"), brandCard);
    statusCaption->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_HINT, true));
    left->addWidget(statusCaption);

    // 现场状态行：默认给操作指引，失败时换成具体原因（摄像头/码内容/测试文件路径）。
    // 26px 高亮字、自动换行；限高防止多路径错误把版面撑爆。
    statusLabel_ = new QLabel(QString::fromUtf8("请扫描现场施工二维码登录"), brandCard);
    statusLabel_->setWordWrap(true);
    statusLabel_->setMinimumHeight(96);
    statusLabel_->setMaximumHeight(240);
    statusLabel_->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_CARD));
    left->addWidget(statusLabel_);
    left->addStretch(2);

    // ── 右卡：开始作业 + 两颗大按钮 ──────────────────────────
    auto *actionCard = new QFrame(this);
    actionCard->setObjectName(QStringLiteral("loginCard"));
    actionCard->setFixedWidth(kActionCardWidth);
    actionCard->setMinimumHeight(kCardMinHeight);
    auto *right = new QVBoxLayout(actionCard);
    right->setContentsMargins(40, 48, 40, 48);
    right->setSpacing(18);
    right->addStretch(1);

    auto *actionTitle = new QLabel(QString::fromUtf8("开始作业"), actionCard);
    actionTitle->setStyleSheet(theme::text(theme::TEXT, theme::FS_PAGE, true));
    right->addWidget(actionTitle);

    auto *actionHint = new QLabel(QString::fromUtf8("请扫描现场张贴的施工二维码完成登录"),
                                  actionCard);
    actionHint->setWordWrap(true);
    actionHint->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_CARD));
    right->addWidget(actionHint);
    right->addSpacing(12);

    scanButton_ = new QPushButton(QString::fromUtf8("扫码登录"), actionCard);
    applyBigButton(scanButton_);
    scanButton_->setStyleSheet(
        loginButtonQss(theme::ACCENT, theme::BG, theme::SKY, theme::SKY_PRESSED));
    connect(scanButton_, &QPushButton::clicked, this, &LoginWidget::onScanClicked);
    right->addWidget(scanButton_);

    auto *divider = new QFrame(actionCard);
    divider->setObjectName(QStringLiteral("loginDivider"));
    divider->setFixedHeight(1);
    right->addWidget(divider);

    exitButton_ = new QPushButton(QString::fromUtf8("退出程序"), actionCard);
    applyBigButton(exitButton_);
    exitButton_->setStyleSheet(
        loginButtonQss(theme::DANGER, theme::BG, theme::DANGER, theme::DANGER_PRESSED));
    connect(exitButton_, &QPushButton::clicked, this, &LoginWidget::exitProgramRequested);
    right->addWidget(exitButton_);

    auto *gateHint = new QLabel(QString::fromUtf8("未登录时不推流、不检测、不产生报警"),
                                actionCard);
    gateHint->setWordWrap(true);
    gateHint->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_HINT));
    right->addWidget(gateHint);
    right->addStretch(2);

    root->addWidget(brandCard, 1);
    root->addWidget(actionCard, 0);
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
 * @brief 更新左侧状态行：失败用高亮警告色并加粗，成功/指引用次要文字色
 *
 * 不弹 QMessageBox 是刻意的：扫码失败在现场是高频率事件，弹窗会多一次确认动作，
 * 而那颗系统按钮只有 24~28px，戴手套按不准。文字行留在页面上，扫码窗格关掉就能看到。
 */
void LoginWidget::setStatus(const QString &text, bool error)
{
    if (!statusLabel_)
        return;
    statusLabel_->setText(text);
    statusLabel_->setStyleSheet(
        theme::text(error ? theme::WARNING : theme::TEXT_MUTED, theme::FS_CARD, error));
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
void LoginWidget::onScanClicked()
{
    QString content;
    QString error;
    setStatus(QString::fromUtf8("正在扫码，请把二维码对准镜头…"), false);
    if (!QrScanDialog::scan(this, &content, &error)) {
        // error 为空 = 用户自己关掉了预览窗口，不是故障，不报；
        // 非空 = 真没解出来/设备打不开 → 状态行 + loginFailed 双出口。
        if (!error.isEmpty()) {
            setStatus(error, true);
            emit loginFailed(error);
        } else {
            setStatus(QString::fromUtf8("请扫描现场施工二维码登录"), false);
        }
        return;
    }

    if (session::ConstructionSession::instance().startLogin(content, &error)) {
        qInfo() << "Login succeeded by QR scan:"
                << session::ConstructionSession::instance().summary();
        setStatus(QString::fromUtf8("登录成功，正在进入…"), false);
        emit loginSucceeded();
        return;
    }

    qWarning() << "QR scan rejected:" << error;
    setStatus(error, true);
    emit loginFailed(error);
}

/**
 * @brief 读「测试登录」的伪造施工信息
 * @param jsonText [out] 文件原文；**不可为空指针**（命中时直接解引用写入）
 * @param err      [out] 失败原因，可为空指针（内部每处都判了 if (err)）
 * @return true = 已把原文写进 jsonText；false = 没读到，原因在 err 里
 *
 * 失败有三类，提示各不相同（现场排障全靠这一行，绝不静默）：
 *   文件不存在（列出**每个试过的路径**）、存在但打不开（带 QFile::errorString）、
 *   存在但内容空白（"测试信息文件是空的"）。
 * 中途某个候选路径存在却读失败就**直接返回**，不再试后面的路径——
 * 这是有意的：空文件/权限问题多半是人为放错位置，继续往下找只会掩盖它。
 */
bool LoginWidget::loadFakePayload(QString *jsonText, QString *err)
{
    // 候选路径按"最可能"排序，**必须多条**：RuntimePaths 全是相对 CWD 的，
    // 经 run.sh 启动时 CWD 是 build/build_rk3588_linux，仓库根下的 plan/ 根本不在
    // 相对路径上；而部署机上 plan/ 既不随克隆分发、也不该分发（伪造信息不进仓）。
    // data/ 那条是部署机上真正可用的落点：data/ 是运行时就存在的数据目录。
    // 新名在前、旧名在后：2026-11-04 起生产示例是 qr-login.json（qr-login-edge-v1），
    // construction_qr.json 是换契约前的同内容副本，现场要是只认旧名也照样能用。
    const QStringList fileNames = {QStringLiteral("/qr-login.json"),
                                   QStringLiteral("/construction_qr.json")};
    const QString cwd = QDir::currentPath();
    QStringList candidates;
    for (const QString &fileName : fileNames) {
        candidates << qEnvironmentVariable("IDGE_PLAN_DIR") + fileName
                   << cwd + QStringLiteral("/plan") + fileName
                   << cwd + QStringLiteral("/../plan") + fileName
                   << cwd + QStringLiteral("/../../plan") + fileName
                   << cwd + QStringLiteral("/../../../plan") + fileName
                   << cwd + QStringLiteral("/data") + fileName;
    }

    QStringList tried;
    for (const QString &raw : candidates) {
        if (raw.isEmpty())
            continue;   // IDGE_PLAN_DIR 未设置时那条是空路径，不算"试过"
        const QString path = QDir::cleanPath(raw);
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

    // 一个都没找到：把每个试过的路径都列出来，现场照着放文件就行，绝不静默也不崩
    if (err) {
        *err = QString::fromUtf8("找不到测试登录信息文件，已尝试：\n%1")
                   .arg(tried.join(QLatin1Char('\n')));
    }
    qWarning() << "Test login payload not found; tried:" << tried;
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
        setStatus(error, true);
        emit loginFailed(error);
        return;
    }

    // 与扫码**完全同一条**路径：不许有第二套解析/校验分支
    if (session::ConstructionSession::instance().startLogin(jsonText, &error)) {
        qInfo() << "Login succeeded by test payload:"
                << session::ConstructionSession::instance().summary();
        setStatus(QString::fromUtf8("测试登录成功，正在进入…"), false);
        emit loginSucceeded();
        return;
    }

    qWarning() << "Test login payload rejected:" << error;
    setStatus(error, true);
    emit loginFailed(error);
}
