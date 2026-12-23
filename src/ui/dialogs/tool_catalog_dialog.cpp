// 文件：tool_catalog_dialog.cpp
// 工器具目录选择弹窗实现：分类栏 + 搜索 + 触摸宫格 + 已选数量栏。
// 展示规则：有名条目可选（显示中文名+代号），空名占位槽显示代号并置灰不可选；
// 点选进底部已选栏（每件带 数量步进/移除），确认后一次返回多件补录。
#include "tool_catalog_dialog.h"
#include "theme.h"

#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMap>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QVBoxLayout>

namespace {
QString pyLower(const std::string& s) {
    return QString::fromUtf8(s.c_str()).toLower();
}
}

ToolCatalogDialog::ToolCatalogDialog(const std::vector<ToolCatalogEntry>& entries,
                                     QWidget* parent)
    : QDialog(parent), entries_(entries) {
    buildUi();
    rebuildGrid();
}

void ToolCatalogDialog::buildUi() {
    setWindowTitle(QStringLiteral("选择工器具"));
    setModal(true);
    resize(1180, 760);
    setStyleSheet(QString("QDialog { background: %1; }").arg(theme::color(theme::BG)));

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(20, 20, 20, 20);
    root->setSpacing(12);

    auto* top = new QHBoxLayout;
    search_edit_ = new QLineEdit(this);
    search_edit_->setPlaceholderText(QStringLiteral("搜索名称 / 代号 / 拼音首字母"));
    search_edit_->setMinimumHeight(56);
    search_edit_->setStyleSheet(QString(
        "QLineEdit { background:%1; color:%2; border:2px solid %3; border-radius:12px;"
        " padding:8px 16px; font-size:%4px; }")
        .arg(theme::color(theme::FIELD), theme::color(theme::TEXT), theme::color(theme::BORDER))
        .arg(theme::FS_CARD));
    top->addWidget(search_edit_, 1);
    auto* closeBtn = new QPushButton(QStringLiteral("关闭"), this);
    closeBtn->setMinimumSize(120, 56);
    closeBtn->setStyleSheet(theme::miniButton(theme::FIELD));
    top->addWidget(closeBtn);
    connect(closeBtn, &QPushButton::clicked, this, &QDialog::reject);
    connect(search_edit_, &QLineEdit::textChanged, this, &ToolCatalogDialog::onSearchChanged);
    root->addLayout(top);

    auto* body = new QHBoxLayout;
    group_list_ = new QListWidget(this);
    group_list_->setFixedWidth(240);
    group_list_->setStyleSheet(QString(
        "QListWidget { background:%1; border:2px solid %2; border-radius:12px; color:%3; }"
        "QListWidget::item { min-height:64px; padding:8px 14px; font-size:%4px; }"
        "QListWidget::item:selected { background:%5; color:%6; border-radius:8px; }")
        .arg(theme::color(theme::PANEL), theme::color(theme::BORDER), theme::color(theme::TEXT))
        .arg(theme::FS_BODY)
        .arg(theme::color(theme::ACCENT), theme::color(theme::BG)));
    QMap<QString, QString> groupTitles;   // group_code -> group_name（entries 已按 code 排序）
    QStringList groupOrder;
    for (const auto& e : entries_) {
        const QString gc = QString::fromUtf8(e.groupCode.c_str());
        if (!groupTitles.contains(gc)) {
            groupTitles.insert(gc, QString::fromUtf8(e.groupName.c_str()));
            groupOrder << gc;
        }
    }
    group_list_->addItem(QStringLiteral("全部"));
    for (const QString& gc : groupOrder)
        group_list_->addItem(QStringLiteral("%1 %2").arg(gc, groupTitles.value(gc)));
    group_list_->setCurrentRow(0);
    currentGroup_.clear();   // "全部"
    connect(group_list_, &QListWidget::currentRowChanged, this, &ToolCatalogDialog::onGroupSelected);
    body->addWidget(group_list_);

    auto* area = new QScrollArea(this);
    area->setWidgetResizable(true);
    area->setFrameShape(QFrame::NoFrame);
    grid_host_ = new QWidget(area);
    grid_ = new QGridLayout(grid_host_);
    grid_->setSpacing(12);
    grid_->setContentsMargins(4, 4, 4, 4);
    area->setWidget(grid_host_);
    body->addWidget(area, 1);
    root->addLayout(body, 1);

    // ── 已选栏：名称 + 数量步进 + 移除；底部确认/取消 ──
    auto* chipsBox = new QGroupBox(QStringLiteral("已选"), this);
    chipsBox->setStyleSheet(QString(
        "QGroupBox { color:%1; font-size:%2px; font-weight:600; border:2px solid %3;"
        " border-radius:12px; margin-top:%4px; }"
        "QGroupBox::title { subcontrol-origin: margin; subcontrol-position: top left;"
        " left:14px; top:2px; }")
        .arg(theme::color(theme::TEXT)).arg(theme::FS_CARD)
        .arg(theme::color(theme::BORDER)).arg(theme::FS_CARD + 10));
    auto* chipsLay = new QVBoxLayout(chipsBox);
    chips_hint_ = new QLabel(QStringLiteral("点选右侧工器具加入已选"), chipsBox);
    chips_hint_->setStyleSheet(QString("color:%1;").arg(theme::color(theme::TEXT_MUTED)));
    chipsLay->addWidget(chips_hint_);
    auto* chipsScroll = new QScrollArea(chipsBox);
    chipsScroll->setWidgetResizable(true);
    chipsScroll->setFrameShape(QFrame::NoFrame);
    chipsScroll->setMaximumHeight(110);
    chipsScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    chipsScroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    chips_host_ = new QWidget(chipsScroll);
    chips_lay_ = new QHBoxLayout(chips_host_);
    chips_lay_->setSpacing(12);
    chips_lay_->addStretch();
    chipsScroll->setWidget(chips_host_);
    chipsLay->addWidget(chipsScroll);
    root->addWidget(chipsBox);

    auto* footer = new QHBoxLayout;
    auto* okBtn = new QPushButton(QStringLiteral("确认补录"), this);
    okBtn->setMinimumSize(180, 56);
    okBtn->setStyleSheet(theme::miniButton(theme::ACCENT));
    connect(okBtn, &QPushButton::clicked, this, &ToolCatalogDialog::onConfirmClicked);
    footer->addStretch();
    footer->addWidget(okBtn);
    root->addLayout(footer);
}

void ToolCatalogDialog::onGroupSelected() {
    const int row = group_list_->currentRow();
    currentGroup_ = row <= 0 ? QString() : group_list_->item(row)->text().split(' ').first();
    rebuildGrid();
}

void ToolCatalogDialog::onSearchChanged() {
    rebuildGrid();
}

void ToolCatalogDialog::rebuildGrid() {
    // 清空旧格子：先 hide 再 deleteLater——deleteLater 要等下一轮事件循环，
    // 不 hide 的话重建瞬间旧按钮会残影叠在新格子上（离屏渲染实测踩过）。
    while (grid_->count() > 0) {
        QLayoutItem* item = grid_->takeAt(0);
        if (QWidget* w = item->widget()) { w->hide(); w->deleteLater(); }
        delete item;
    }

    const QString keyword = search_edit_->text().trimmed().toLower();

    QList<const ToolCatalogEntry*> shown;
    for (const auto& e : entries_) {
        const QString name = QString::fromUtf8(e.name.c_str());
        const QString code = QString::fromUtf8(e.code.c_str());
        const QString gc = QString::fromUtf8(e.groupCode.c_str());
        if (keyword.isEmpty() && !currentGroup_.isEmpty() && gc != currentGroup_) continue;
        if (!keyword.isEmpty()) {
            const bool hit = name.toLower().contains(keyword)
                          || code.toLower().contains(keyword)
                          || pyLower(e.pinyin).contains(keyword);
            if (!hit) continue;
        }
        shown.append(&e);
    }

    int col = 0, row = 0;
    const int cols = 4;   // 右侧可视宽约 880px，170+12 的格子放 4 列不横滚
    for (const ToolCatalogEntry* e : shown) {
        const QString name = QString::fromUtf8(e->name.c_str());
        const QString code = QString::fromUtf8(e->code.c_str());
        auto* btn = new QPushButton(name.isEmpty() ? code : QStringLiteral("%1\n%2").arg(name, code), grid_host_);
        btn->setMinimumSize(170, 96);
        btn->setStyleSheet(QString(
            "QPushButton { background:%1; color:%2; border:2px solid %3; border-radius:14px;"
            " font-size:%4px; font-weight:600; padding:6px; }"
            "QPushButton:hover { border-color:%5; }"
            "QPushButton:disabled { color:%6; border-style:dashed; }")
            .arg(theme::color(theme::PANEL), theme::color(theme::TEXT), theme::color(theme::BORDER))
            .arg(theme::FS_BODY)
            .arg(theme::color(theme::ACCENT), theme::color(theme::TEXT_MUTED)));
        btn->setEnabled(!name.isEmpty());   // 占位代号不可选
        const QString labelKey = e->aiLabel.empty() ? name : QString::fromUtf8(e->aiLabel.c_str());
        const QString displayName = name;
        connect(btn, &QPushButton::clicked, this, [this, labelKey, displayName]() {
            if (!pending_.contains(labelKey)) {
                pending_[labelKey] = 1;
                pendingNames_[labelKey] = displayName;
            } else {
                pending_[labelKey] += 1;   // 再点一次 = 加一件，与步进等价
            }
            rebuildChips();
        });
        grid_->addWidget(btn, row, col);
        if (++col >= cols) { col = 0; ++row; }
    }
    grid_->setRowStretch(row + 1, 1);
    grid_->setColumnStretch(cols, 1);
}

void ToolCatalogDialog::rebuildChips() {
    while (chips_lay_->count() > 1) {   // 末尾的 stretch 保留
        QLayoutItem* item = chips_lay_->takeAt(0);
        if (QWidget* w = item->widget()) { w->hide(); w->deleteLater(); }
        delete item;
    }
    chips_hint_->setVisible(pending_.isEmpty());
    for (auto it = pending_.begin(); it != pending_.end(); ++it) {
        auto* chip = new QWidget(chips_host_);
        chip->setStyleSheet(QString("background:%1; border:2px solid %2; border-radius:12px;")
                                .arg(theme::color(theme::PANEL), theme::color(theme::ACCENT)));
        auto* lay = new QHBoxLayout(chip);
        lay->setContentsMargins(14, 8, 10, 8);
        lay->setSpacing(10);
        auto* lab = new QLabel(QStringLiteral("%1 ×").arg(pendingNames_.value(it.key())), chip);
        lab->setStyleSheet(QString("color:%1; font-size:%2px; font-weight:600; border:none;")
                               .arg(theme::color(theme::TEXT)).arg(theme::FS_CARD));
        auto* spin = new QSpinBox(chip);
        spin->setRange(1, 999);
        spin->setValue(it.value());
        spin->setMinimumHeight(48);
        spin->setStyleSheet(QString(
            "QSpinBox { background:%1; color:%2; border:2px solid %3; border-radius:8px;"
            " font-size:%4px; }")
            .arg(theme::color(theme::FIELD), theme::color(theme::TEXT), theme::color(theme::BORDER))
            .arg(theme::FS_CARD));
        const QString key = it.key();
        connect(spin, QOverload<int>::of(&QSpinBox::valueChanged), this,
                [this, key](int v) { pending_[key] = v; });
        auto* rm = new QPushButton("×", chip);
        rm->setFixedSize(48, 48);
        rm->setStyleSheet(QString(
            "QPushButton { background:transparent; color:%1; border:none; font-size:%2px; }")
            .arg(theme::color(theme::DANGER)).arg(theme::FS_PAGE));
        connect(rm, &QPushButton::clicked, this, [this, key]() {
            pending_.remove(key);
            pendingNames_.remove(key);
            rebuildChips();
        });
        lay->addWidget(lab);
        lay->addWidget(spin);
        lay->addWidget(rm);
        chips_lay_->insertWidget(chips_lay_->count() - 1, chip);
    }
}

void ToolCatalogDialog::onConfirmClicked() {
    if (pending_.isEmpty()) return;
    selections_ = pending_;
    names_ = pendingNames_;
    accept();
}
