#pragma once

// ============================================================================
// construction_detail_dialog.h - 「当前登录的施工信息」详情框
// ============================================================================
//
// 入口：标题栏右上角那颗登录人角标（frmMain::sessionBadge_）。
// 职责：把此刻会话里的施工信息整份列出来，让岗位上的人不翻报警详情就能确认
//       "现在系统记的是哪一班"。换班没退出登录时，这个确认动作是唯一的补救口。
//
// 「更多」返回 Accepted，由主窗口打开调试设置。「退出登录」由主窗口在
// 模态框退出后另行确认，关闭按钮和 Esc 均不执行操作。
//
// 打开时读一次 snapshot()，之后会话即使变了也不回查——框里显示的就是它打开那一刻的
// 登录态。字段渲染走 ConstructionInfo::fields()，与报警详情框同一个口径：
// 协议加字段时这里自动多一行，不需要改本文件。
// ============================================================================

#include <QDialog>

class ConstructionDetailDialog : public QDialog
{
public:
    explicit ConstructionDetailDialog(QWidget *parent = nullptr);

    // 用户是否按了「退出登录」（按了才会顺带把本框关掉）
    bool logoutRequested() const { return logoutRequested_; }

private:
    void setupUi();

    bool logoutRequested_ = false;
};
