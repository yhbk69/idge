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
// 版面（2026-12-01 精简）：仅保留 **logo（IDGE + 品牌标题 + 强调线）** 与
// **扫码登录 / 退出程序** 两颗大按钮（96px ≈ 10.8mm、640px 宽、间距 32px），
// 移除所有说明性文字、卡片与边框——整页就是渐变背景 + logo + 两按钮。
// 所有色值走 theme::color()，亮/暗主题都成立。「退出程序」是全机唯一的退出通道之一
// （另一条是标题栏 ×），顶部导航那颗叫「退出登录」。「测试登录」是点 IDGE 字样的隐蔽入口。
// 本页不放摄像头预览；登录失败只经 loginFailed 写 frmMain 日志，页面上不放状态文字。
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
    void loginFailed(const QString &reason);   ///< 登录失败原因，写入 frmMain 日志
    void exitProgramRequested();               ///< 走 frmMain::systemExit()（按所在屏居中）

private slots:
    void onScanClicked();
    void onTestLoginClicked();                 ///< 由 IDGE 隐藏入口触发

private:
    // 伪造信息的落点：按候选路径顺序找第一个存在的文件，全找不到时
    // err 里把**每个试过的路径都列出来**（现场排障靠这行，绝不静默）
    static bool loadFakePayload(QString *jsonText, QString *err);

    QLabel *kicker_ = nullptr;
    QPushButton *scanButton_ = nullptr;
    QPushButton *exitButton_ = nullptr;
};
