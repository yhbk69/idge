/**
 * @file login_widget.cpp
 * @brief 扫码登录页实现（主界面放行前的门；头文件的口径与版面说明见 login_widget.h）
 *
 * 本页只做三件事：把二维码原文（或伪造 JSON）交给 ConstructionSession::startLogin()、
 * 把结果作为信号报给 frmMain、把失败原因经 loginFailed 报给 frmMain 日志。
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
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPushButton>
#include <QSizePolicy>
#include <QVBoxLayout>

namespace {

// 大按钮统一口径：T1 档高度由 blacksoft.css 给不了（本页控件是代码建的，
// 不吃 [nav="top"] 那条选择器），所以这里显式写死 72px + 18px 字。
QString bigButtonQss(const char *bg, const char *fg, const char *pressed)
{
    return QString(
               "QPushButton { background:%1; color:%2; border:none; border-radius:10px;"
               "font-size:%3px; font-weight:600; padding:14px 24px; }"
               "QPushButton:hover { background:%4; }"
               "QPushButton:pressed { background:%5; }")
        .arg(bg, fg)
        .arg(theme::FS_NAV_TOUCH)
        .arg(QString::fromLatin1(bg))   // 登录页按钮不做 hover 变色，保持静态大色块
        .arg(pressed);
}

// 统一给三颗大按钮上触屏尺寸，直接取 theme::TOUCH_MAIN_H（T1 档总高 76px，
// ≈8.5mm，岗位戴手套也按得到；审计 P3-2：本页原写死 72，与档位脱节）。
// 只给**最小高度** + 横向 Expanding，不 setFixedSize：宽度由按钮列那一层
// （kButtonColumnWidth）定，这里写死就会和列宽互相顶；高度用 minimum 是因为
// QSS 的 padding 会把内容顶高，固定高反而可能截字。
void applyBigButton(QPushButton *button)
{
    button->setMinimumHeight(theme::TOUCH_MAIN_H);
    button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    button->setCursor(Qt::PointingHandCursor);
}

// 右侧按钮列的宽度：480px ≈ 54mm，竖排三颗在这个宽度上文字不挤、命中区也够；
// 再宽就要吃掉左侧品牌块的空间，1920 宽下两边都不好看。
constexpr int kButtonColumnWidth = 480;

} // namespace

/**
 * @brief 构造登录页：左品牌块 + 右三颗竖排大按钮（GUI 线程，纯建控件，不起定时器）
 *
 * 信号出口只有 loginSucceeded / loginFailed / exitProgramRequested 三条，
 * 本页不认识 frmMain 的任何内部状态——frmMain 把它 insertWidget 成 stackedWidget
 * 的第 0 页并接这三条线（见 frmmain.cpp 的 initNewPages）。
 * 刻意不做的事：不放常驻摄像头预览（会一直占着 /dev/videoNN，见文件头）；
 * 也不放状态行——失败原因只经 loginFailed 进 frmMain 日志，页面保持干净。
 */
LoginWidget::LoginWidget(QWidget *parent) : QWidget(parent)
{
    auto *root = new QHBoxLayout(this);
    root->setContentsMargins(64, 48, 64, 48);
    root->setSpacing(56);

    // ── 左：设备身份 + 状态 ─────────────────────────────────
    auto *left = new QVBoxLayout;
    left->setSpacing(14);
    left->addStretch(1);

    auto *kicker = new QLabel(QString::fromUtf8("IDGE"), this);
    kicker->setStyleSheet(QString("QLabel { color:%1; font-size:%2px; font-weight:700; }")
                              .arg(theme::ACCENT)
                              .arg(theme::FS_PAGE));
    // 隐蔽调试入口：「测试登录」不给现场用，点这行品牌字样才触发（见 eventFilter）
    kicker->installEventFilter(this);
    kicker_ = kicker;
    left->addWidget(kicker);

    // 品牌块：与顶部标题同源文案（frmmain.cpp 里 labTitle 写的是"施工行为监测与分析"）。
    // theme 字阶最高一档是 FS_KPI=34，落地页要能隔着一两米认出这是哪台设备，
    // 所以这里按 52px 写死——它不是通用文字档，别处不要照抄。
    auto *brand = new QLabel(QString::fromUtf8("施工行为监测与分析"), this);
    brand->setStyleSheet(QString("QLabel { color:%1; font-size:52px; font-weight:700; }")
                             .arg(theme::TEXT));
    left->addWidget(brand);

    left->addStretch(2);

    // ── 右：两个操作，竖排 ─────────────────────────────────
    auto *rightColumn = new QWidget(this);
    rightColumn->setFixedWidth(kButtonColumnWidth);
    auto *right = new QVBoxLayout(rightColumn);
    right->setContentsMargins(0, 0, 0, 0);
    right->setSpacing(20);
    right->addStretch(1);

    scanButton_ = new QPushButton(QString::fromUtf8("扫码登录"), rightColumn);
    applyBigButton(scanButton_);
    scanButton_->setStyleSheet(bigButtonQss(theme::ACCENT, theme::BG, theme::BTN_SECONDARY_HOVER));
    connect(scanButton_, &QPushButton::clicked, this, &LoginWidget::onScanClicked);

    exitButton_ = new QPushButton(QString::fromUtf8("退出程序"), rightColumn);
    applyBigButton(exitButton_);
    exitButton_->setStyleSheet(bigButtonQss(theme::DANGER, "#FFFFFF", theme::DANGER_PRESSED));
    connect(exitButton_, &QPushButton::clicked, this, &LoginWidget::exitProgramRequested);

    right->addWidget(scanButton_);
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
void LoginWidget::onScanClicked()
{
    QString content;
    QString error;
    if (!QrScanDialog::scan(this, &content, &error)) {
        // error 为空 = 用户自己关掉了预览窗口，不是故障，不报；
        // 非空 = 真没解出来/设备打不开 → 经 loginFailed 进 frmMain 日志。
        if (!error.isEmpty())
            emit loginFailed(error);
        return;
    }

    if (session::ConstructionSession::instance().startLogin(content, &error)) {
        qInfo() << "Login succeeded by QR scan:"
                << session::ConstructionSession::instance().summary();
        emit loginSucceeded();
        return;
    }

    qWarning() << "QR scan rejected:" << error;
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
        emit loginFailed(error);
        return;
    }

    // 与扫码**完全同一条**路径：不许有第二套解析/校验分支
    if (session::ConstructionSession::instance().startLogin(jsonText, &error)) {
        qInfo() << "Login succeeded by test payload:"
                << session::ConstructionSession::instance().summary();
        emit loginSucceeded();
        return;
    }

    qWarning() << "Test login payload rejected:" << error;
    emit loginFailed(error);
}
