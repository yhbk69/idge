#pragma once

// ============================================================================
// login_widget.h - 扫码登录页（主界面放行前的门）
// ============================================================================
//
// 职责：只做"拿到一份施工信息 JSON 文本 → 交给 ConstructionSession 校验登录"，
// 然后把结果作为信号报给 frmMain。页面本身不判定字段、不解析 JSON、不存会话，
// 所以将来字段格式改动不会牵到界面（改的地方只有 ConstructionInfo）。
//
// 两个登录入口走的是**同一条** ConstructionSession::startLogin(qrText) 路径：
//   扫码登录 → QrScanDialog::scan() 实时扫出码内原文（打开即扫、无快门键；
//              解出即返回，**不显示码内内容、没有确认键**，直接登录）
//   测试登录 → 读 plan/construction_qr.json（伪造信息，多候选路径，见 .cpp）
// 没有第二套解析/校验分支，测试登录通过就等于扫码登录通过。
//
// 版面（2026-11-27 整体重做）：**左品牌卡 + 右操作卡**两栏，页面自己持有渐变背景。
// 左卡给设备身份（IDGE / 品牌 / 副标题 / 强调线）与现场状态行；右卡给「开始作业」
// 标题、扫码指引、扫码登录与退出程序两颗 T1 大按钮（82px ≈ 9.2mm）、门禁说明。
// 所有色值都经 theme::color() 映射，默认亮色浅底深字，切到暗色也保持同样层次；
// 「退出程序」是全机唯一的退出通道之一（另一条是标题栏 ×），顶部导航那颗叫「退出登录」。
// 「测试登录」不上面：入口是**点左侧 IDGE 字样**（隐藏入口，只给调试人员用）。
// 本页不放摄像头预览：预览在扫码窗格里，页面常驻会让门禁一直占着 /dev/video22。
//
// 现场可见的状态行：扫码/测试登录失败原因同时进日志和页面，26px 高亮字，
// 不泄密、不弹窗（弹窗按钮又是一轮误触源）。
//
// ============================================================================

#include <QWidget>

class QEvent;
class QLabel;
class QPushButton;

class LoginWidget : public QWidget
{
    Q_OBJECT

public:
    explicit LoginWidget(QWidget *parent = nullptr);

protected:
    // 隐藏入口：IDGE 不是按钮，只有这里接住它的鼠标释放
    bool eventFilter(QObject *watched, QEvent *event) override;

signals:
    void loginSucceeded();                     ///< 会话已写好，frmMain 放行主界面并开流
    void loginFailed(const QString &reason);   ///< 登录失败原因，同时写日志与本页状态行
    void exitProgramRequested();               ///< 走 frmMain::systemExit()（按所在屏居中）

private slots:
    void onScanClicked();
    void onTestLoginClicked();                 ///< 由 IDGE 隐藏入口触发

private:
    void setStatus(const QString &text, bool error);  ///< 更新左侧状态行（失败用高亮警告色）

    // 伪造信息的落点：按候选路径顺序找第一个存在的文件，全找不到时
    // err 里把**每个试过的路径都列出来**（现场排障靠这行，绝不静默）
    static bool loadFakePayload(QString *jsonText, QString *err);

    QLabel *kicker_ = nullptr;
    QLabel *statusLabel_ = nullptr;   ///< 左侧状态行：扫码指引 / 失败原因（现场可见）
    QPushButton *scanButton_ = nullptr;
    QPushButton *exitButton_ = nullptr;
};
