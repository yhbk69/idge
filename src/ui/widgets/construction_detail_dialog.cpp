// ============================================================================
// construction_detail_dialog.cpp - 「当前登录的施工信息」详情框实现
// ============================================================================

#include "construction_detail_dialog.h"

#include "construction_session.h"
#include "qthelper.h"   // enableTouchScroll：字段区现在包在 QScrollArea 里
#include "theme.h"

#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QVector>

namespace {

// QSS 的 font-size 只改绘制不改 QLabel 的字体度量：sizeHint 仍按控件默认
// 字体算，行高按小字排，16px 的字就被截掉下半截、行距也显得挤（实测踩过）。
// 所以 QSS 之外必须把 QFont 同步设成同一像素字号，布局才按真实字高分配。
void applyPixelFont(QLabel *label, int px, bool bold)
{
    QFont font = label->font();
    font.setPixelSize(px);
    font.setBold(bold);
    label->setFont(font);
}

QLabel *makeValueLabel(const QString &text)
{
    QLabel *val = new QLabel(text);
    // 字号取 FS_CARD：这页唯一的用途是"确认现在记的是哪一班"，字必须一眼读全
    val->setStyleSheet(theme::text(theme::TEXT, theme::FS_CARD, true));
    applyPixelFont(val, theme::FS_CARD, true);
    // 现场要照着抄电话号码，值必须能选中（触屏上的长按选中走的就是鼠标事件）
    val->setTextInteractionFlags(Qt::TextSelectableByMouse);
    val->setWordWrap(true);
    return val;
}

} // namespace

ConstructionDetailDialog::ConstructionDetailDialog(QWidget *parent)
    : QDialog(parent)
{
    setupUi();
}

void ConstructionDetailDialog::setupUi()
{
    const session::ConstructionInfo info = session::ConstructionSession::instance().snapshot();

    setWindowTitle(QString::fromUtf8("施工详情"));
    setMinimumSize(520, 420);
    // 紧凑框：这是一个"读信息 + 两个动作"的小框，近全屏放大既空旷，
    // 固定尺寸又会把底部按钮截掉；字段区已有滚动区兜行数，尺寸由本框自己定。
    QtHelper::markTouchDialogCompact(this);
    setStyleSheet(QString("QDialog { background:%1; }").arg(theme::color(theme::PANEL)));

    auto *mainLay = new QVBoxLayout(this);
    mainLay->setContentsMargins(24, 24, 24, 24);
    mainLay->setSpacing(16);

    // 不放大标题与说明文字（2026-12-04 口径）：这个框唯一的用途是把字段读出来，
    // "这是哪一班"由字段本身回答，窗口标题「施工详情」已经说明了它是什么。

    // 逐键渲染：fields() 里有什么就列什么，加字段不改本文件（口径见 construction_session.h）。
    // 字段行数不受控（协议加键、长值折行都会撑高），所以网格包进 QScrollArea：
    // 超出可视区就滑着看，而不是把底部截掉。
    auto *grid = new QGridLayout();
    grid->setHorizontalSpacing(16);
    grid->setVerticalSpacing(14);
    int row = 0;
    const QVector<session::ConstructionField> fields = session::ConstructionInfo::fields(info.toJson());
    for (const session::ConstructionField &f : fields) {
        auto *label = new QLabel(f.label + QStringLiteral("："));
        label->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_CARD));
        applyPixelFont(label, theme::FS_CARD, false);
        label->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        grid->addWidget(label, row, 0);
        grid->addWidget(makeValueLabel(f.value), row, 1);
        ++row;
    }
    auto *gridScroll = new QScrollArea;
    gridScroll->setWidgetResizable(true);
    gridScroll->setFrameShape(QFrame::NoFrame);
    auto *gridHost = new QWidget;
    gridHost->setLayout(grid);
    gridScroll->setWidget(gridHost);
    QtHelper::enableTouchScroll(gridScroll);   // 运行期才建的框，全量扫描扫不到它
    mainLay->addWidget(gridScroll, 1);

    // 底部两颗钮分置两端、中间留弹：退出登录是**有后果**的动作（停四路检测、
    // 合回登录门），跟"关闭"挨着放就会被一次顺手的误触替掉。
    auto *btnRow = new QHBoxLayout();
    btnRow->setSpacing(12);

    auto *logoutBtn = new QPushButton(QString::fromUtf8("退出登录"));
    logoutBtn->setStyleSheet(QString("QPushButton { color:%1; background:%2; border:none; border-radius:6px;"
                                     "min-height:%3px; padding:8px 28px; font-size:%4px; }"
                                     "QPushButton:hover { background:%5; }")
                                 .arg(theme::color(theme::BG), theme::color(theme::DANGER))
                                 .arg(theme::TOUCH_MAIN_MIN_H)
                                 .arg(theme::FS_CARD)
                                 .arg(theme::color(theme::DANGER)));
    // 这里只记下"用户要退"并把框关掉；真正的登出由调用方在 exec() 返回后走
    // frmMain::onLogoutRequested()。理由见头文件：那一步还要弹自己的确认框，
    // 套在本框的模态循环里就是两层模态，确认框压在详情框下面按不到。
    connect(logoutBtn, &QPushButton::clicked, this, [this]() {
        logoutRequested_ = true;
        reject();
    });
    btnRow->addWidget(logoutBtn);
    btnRow->addStretch();

    auto *closeBtn = new QPushButton(QString::fromUtf8("关闭"));
    closeBtn->setStyleSheet(QString("QPushButton { color:%1; background:%2; border:none; border-radius:6px; "
                                    "min-height:%3px; padding:8px 28px; font-size:%4px; }"
                                    "QPushButton:hover { background:%5; }")
                                .arg(theme::color(theme::TEXT), theme::color(theme::BTN_SECONDARY))
                                .arg(theme::TOUCH_MAIN_MIN_H)
                                .arg(theme::FS_CARD)
                                .arg(theme::color(theme::BTN_SECONDARY_HOVER)));
    connect(closeBtn, &QPushButton::clicked, this, &QDialog::accept);
    btnRow->addWidget(closeBtn);

    mainLay->addLayout(btnRow);

    // adjustSize 在部分平台（含 offscreen）不会把窗口撑到 sizeHint，
    // 网格行会被压成 0 高、文字截断——这里显式给一个够装的默认尺寸；
    // 字段超出滚动区高度时靠滑看，不再靠撑窗。
    resize(760, 680);
}
