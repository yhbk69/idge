/**
 * @file tools/theme_shot/main.cpp
 * @brief 全局皮肤离屏出图：复刻 frmMain::initStyle() 的加载链，验证
 *        app-main 对齐批次（2026-12-18）的顶栏胶囊导航、按钮/输入件圆角与明暗双档映射。
 * 用法：QT_QPA_PLATFORM=offscreen ./build/build_rk3588_linux/theme_shot <出图目录> [light|dark]
 * 省略第二参数时 light/dark 各出一张（子进程方式分别跑，避免同进程换肤残留）。
 */
#include <QApplication>
#include <QDir>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPixmap>
#include <QPushButton>
#include <QToolButton>
#include <QVBoxLayout>

#include "qthelper.h"
#include "theme.h"

namespace {

/// 与 frmMain::initStyle 同链路：读原始 css → adaptStyleSheet → 应用级 setStyleSheet
void applySkin()
{
    QString qss = QtHelper::getStyle(":/qss/blacksoft.css");
    if (!qss.isEmpty()) {
        qss = theme::adaptStyleSheet(qss);
        qApp->setPalette(QPalette(QColor(qss.mid(20, 7))));
        qApp->setStyleSheet(qss);
    }
}

QWidget *buildTopBar(QWidget *parent)
{
    auto *bar = new QWidget(parent);
    bar->setProperty("form", "title");
    auto *lay = new QHBoxLayout(bar);
    lay->setContentsMargins(10, 5, 10, 5);
    lay->setSpacing(8);

    auto *nav = new QWidget(bar);
    nav->setProperty("nav", "top");
    auto *navLay = new QHBoxLayout(nav);
    navLay->setContentsMargins(0, 0, 0, 0);
    navLay->setSpacing(8);
    const QStringList items = {QString::fromUtf8("视频监控"), QString::fromUtf8("电子围栏"),
                               QString::fromUtf8("报警数据"), QString::fromUtf8("智能识别"),
                               QString::fromUtf8("调试设置")};
    for (int i = 0; i < items.size(); ++i) {
        auto *btn = new QToolButton(nav);
        btn->setText(items[i]);
        btn->setCheckable(true);
        btn->setChecked(i == 0);
        btn->setMinimumWidth(160);
        QFont f = btn->font();
        f.setPixelSize(theme::FS_NAV_TOUCH);
        btn->setFont(f);
        navLay->addWidget(btn);
    }
    // 与 frmmain_pages.cpp 同构：分隔线 + 退出登录都在 widgetTop 内
    auto *divider = new QLabel(QStringLiteral("|"), nav);
    divider->setObjectName(QStringLiteral("navDivider"));
    divider->setAlignment(Qt::AlignCenter);
    divider->setStyleSheet(QString("color:%1; font-size:%2px; padding:0 6px;")
                               .arg(theme::color(theme::BORDER))
                               .arg(theme::FS_NAV_TOUCH));
    navLay->addWidget(divider);
    auto *exitBtn = new QToolButton(nav);
    exitBtn->setObjectName(QStringLiteral("btnExit"));
    exitBtn->setText(QString::fromUtf8("退出登录"));
    exitBtn->setCheckable(true);
    navLay->addWidget(exitBtn);
    lay->addWidget(nav);
    lay->addStretch();

    auto *badge = new QPushButton(QString::fromUtf8("张建国 · 穗深城际"), bar);
    badge->setMinimumHeight(theme::TOUCH_MAIN_H);
    badge->setStyleSheet(QString("QPushButton { color:%1; background:%2; border:none;"
                                 "border-radius:%3px; padding:0 20px; font-size:%4px; }")
                             .arg(theme::color(theme::ACCENT), theme::color(theme::HOVER))
                             .arg(theme::TOUCH_MAIN_H / 2)
                             .arg(theme::FS_NAV_TOUCH));
    lay->addWidget(badge);
    return bar;
}

QWidget *buildSamples(QWidget *parent)
{
    auto *root = new QWidget(parent);
    root->setObjectName(QStringLiteral("shotRoot"));
    root->setStyleSheet(QString("QWidget#shotRoot{background:%1;}").arg(theme::color(theme::BG)));
    auto *col = new QVBoxLayout(root);
    col->setContentsMargins(24, 24, 24, 24);
    col->setSpacing(16);

    auto *row1 = new QHBoxLayout;
    auto *edit = new QLineEdit(root);
    edit->setPlaceholderText(QString::fromUtf8("输入件圆角 12"));
    edit->setMinimumWidth(320);
    auto *btnPlain = new QPushButton(QString::fromUtf8("默认钮"), root);
    auto *btnPrimary = new QPushButton(QString::fromUtf8("主操作钮"), root);
    btnPrimary->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
    auto *btnChecked = new QPushButton(QString::fromUtf8("选中态"), root);
    btnChecked->setCheckable(true);
    btnChecked->setChecked(true);
    row1->addWidget(edit);
    row1->addWidget(btnPlain);
    row1->addWidget(btnPrimary);
    row1->addWidget(btnChecked);
    col->addLayout(row1);

    auto *group = new QGroupBox(QString::fromUtf8("分组框圆角 12 / 标题 accent"), root);
    group->setStyleSheet(theme::panel());
    auto *gl = new QHBoxLayout(group);
    auto *chip = new QLabel(QString::fromUtf8("已处置"), group);
    chip->setStyleSheet(theme::chip(theme::ONSOLID, theme::INFO, theme::FS_BADGE, 6));
    auto *chipDanger = new QLabel(QString::fromUtf8("危险"), group);
    chipDanger->setStyleSheet(theme::chip(theme::ONSOLID, theme::DANGER, theme::FS_BADGE, 6));
    gl->addWidget(chip);
    gl->addWidget(chipDanger);
    gl->addStretch();
    col->addWidget(group);

    auto *card = new QWidget(root);
    card->setObjectName(QStringLiteral("alarmItem"));
    card->setMinimumHeight(theme::TOUCH_TABLE_ROW);
    auto *cl = new QHBoxLayout(card);
    auto *thumb = new QLabel(card);
    thumb->setObjectName(QStringLiteral("alarmThumb"));
    thumb->setFixedSize(96, 60);
    thumb->setAlignment(Qt::AlignCenter);
    thumb->setText(QString::fromUtf8("缩略图"));
    auto *title = new QLabel(QString::fromUtf8("人员越界 · 通道2"), card);
    title->setObjectName(QStringLiteral("alarmClass"));
    cl->addWidget(thumb);
    cl->addWidget(title);
    cl->addStretch();
    col->addWidget(card);
    return root;
}

}  // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    const QString outDir = argc > 1 ? QString::fromLocal8Bit(argv[1]) : QStringLiteral("/tmp/theme_shot");
    const QString mode = argc > 2 ? QString::fromLocal8Bit(argv[2]) : QStringLiteral("light");
    QDir().mkpath(outDir);
    QtHelper::setFont(24);

    theme::setMode(mode == QLatin1String("dark") ? theme::Mode::Dark : theme::Mode::Light);
    applySkin();

    QWidget shell;
    shell.resize(1280, 560);
    auto *lay = new QVBoxLayout(&shell);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(0);
    lay->addWidget(buildTopBar(&shell));
    lay->addWidget(buildSamples(&shell), 1);

    shell.show();
    QApplication::processEvents();
    shell.grab().save(outDir + "/" + mode + ".png");
    qInfo("saved: %s/%s.png", qUtf8Printable(outDir), qUtf8Printable(mode));
    return 0;
}
