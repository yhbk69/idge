#ifndef TOOL_CATALOG_DIALOG_H
#define TOOL_CATALOG_DIALOG_H

/**
 * @file tool_catalog_dialog.h
 * @brief 工器具目录选择弹窗（人工补录入口，多选+数量）
 *
 * tool_catalog 表的 100 个槽位按分类展示：左侧分类栏 + 右侧宫格，
 * 搜索匹配中文名/代号/拼音首字母。空名占位槽（只有代号）置灰不可选。
 * 点选条目进入底部"已选"栏，可直接调数量；确认后一次返回多件补录。
 * 数据由调用方注入（服务层 catalog()），本对话框不碰数据库。
 */

#include <QDialog>
#include <QMap>
#include <string>
#include <vector>

#include "business_db_manager.h"   // ToolCatalogEntry

class ToolCatalogDialog : public QDialog {
    Q_OBJECT
public:
    explicit ToolCatalogDialog(const std::vector<ToolCatalogEntry>& entries,
                               QWidget* parent = nullptr);

    /// 确认后的补录清单：明细合并键（24 个 AI 类=英文标签，扩展类=中文名）-> 件数
    const QMap<QString, int>& selections() const { return selections_; }
    /// 合并键 -> 中文显示名（调用方修正表行标题用）
    const QMap<QString, QString>& displayNames() const { return names_; }

private slots:
    void onSearchChanged();
    void onGroupSelected();
    void onConfirmClicked();

private:
    void buildUi();
    void rebuildGrid();     // 按 当前分类+搜索词 重排右侧宫格
    void rebuildChips();    // 已选栏：名称 + 数量步进 + 移除

    std::vector<ToolCatalogEntry> entries_;
    QMap<QString, int> pending_;      // 会话内暂存：label -> count
    QMap<QString, QString> pendingNames_;
    QMap<QString, int> selections_;   // accept 后对外可见
    QMap<QString, QString> names_;
    QString currentGroup_;
    class QLineEdit* search_edit_ = nullptr;
    class QListWidget* group_list_ = nullptr;
    class QGridLayout* grid_ = nullptr;
    class QWidget* grid_host_ = nullptr;
    class QHBoxLayout* chips_lay_ = nullptr;
    class QWidget* chips_host_ = nullptr;
    class QLabel* chips_hint_ = nullptr;
};

#endif // TOOL_CATALOG_DIALOG_H
