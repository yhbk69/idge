/**
 * @file frmmain_settings.cpp
 * @brief 调试设置页的页签骨架与全局阈值配置。
 */

#include "frmmain.h"
#include "ui_frmmain.h"
#include "iconhelper.h"
#include "qthelper.h"
#include "theme.h"
#include "SharedTypes.hpp"
#include "ConfigManager.h"
#include "frmvideowindow.h"
#include "player_widget.h"
#include "dashboard_widget.h"
#include "alarm_list_widget.h"
#include "alarm_manager.h"
#include "alarm_labels.h"   // 类名中文显示（label_zh.txt），仅本机 UI
#include "video_alarm_widget.h"
#include "fence_manager.h"
#include "fence_frame_renderer.h"   // setFrameProvider：HTTP apply 生效画面叠真实帧
#include "ws_client.h"
#include "alarm_uplink.h"
#include "http_file_service.h"   // 报警媒体的内嵌文件服务（url 模式；装配点在此）
#include "rtsp_live_service.h"    // 带检测框视频的 RTSP 直播分发（§6.1 liveUrl 优先指它）
#include "pad_ws_server.h"        // Pad 接口 v1 的入站 WS 服务端（本机是服务端；装配点在此）
#include "pad_wire.h"             // defaultDeviceId()：HTTP 面的 device_id 与 WS 那条同源
#include "pad_http_server.h"      // Pad 接口 v1 的入站 HTTP `/api/` 服务端（§4~§7；装配点在此）
#include "pad_http_api.h"         // 按配置装配那四条章节的路由
#include "roll_call_widget.h"
#include "equipment_inventory_widget.h"
#include "smart_recognition_widget.h"
#include "login_widget.h"        // 扫码登录页（stackedWidget 第 0 页 = 门）
#include "fence_manage_widget.h" // 电子围栏管理页（§5 围栏的本地管理）
#include "qr_scan_dialog.h"      // captureFrameAsImage（围栏管理页背景帧复用通道解码器）
#include "construction_session.h"
#include "construction_detail_dialog.h"  // 点右上角登录人弹出的施工详情
#include "stream_editor_dialog.h"        // 视频流注册表（video.sources[]）编辑对话框
#include "stream_model_link.h"           // 视频流 ↔ 模型 的双向只读展示口径
#include "roll_call_service.h"
#include "equipment_inventory_service.h"
#include "model_registry.h"
#include "runtime_paths.h"
#include "easy_timer.h"  // yolo11_model.hpp 依赖 TIMER（与 ppe_task 同序）
#include <QScrollBar>   // 日志区"只在贴底时跟随"要读滚动条位置
#include "yolo11_model.hpp"
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QLabel>
#include <QTimer>
#include <QToolButton>
#include <QMessageBox>
#include <QPushButton>
#include <QGuiApplication>
#include <QScreen>
#include <QLineEdit>
#include <QGroupBox>
#include <QButtonGroup>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QVBoxLayout>
#include <QFileDialog>
#include <QApplication>
#include <QHeaderView>
#include <QIcon>
#include <QInputDialog>
#include <QScrollArea>
#include <QCheckBox>
#include <QListWidget>
#include <QDialogButtonBox>
#include <QSpinBox>
#include <QDoubleSpinBox>
#include <QTableWidget>
#include <QProcess>
#include <QComboBox>
#include <QHash>
#include <QOpenGLWidget>
#include <QOpenGLFunctions>
#include <QSurfaceFormat>

#include "frmmain_settings_p.h"

// ==========================================
// 调试帮助页初始化
// ==========================================


// 当前配置解析出的推理任务总数 = 各通道实际用到的模型数之和。
// 一个任务一个 PpeTask 线程，所以这个数字就是"推理线程数"的真实值；
// 实际线程数由各通道解析出的模型数决定。
int configuredTaskCount()
{
    ConfigManager &cfg = ConfigManager::instance();
    int n = 0;
    for (int ch = 0; ch < cfg.channelCount(); ++ch)
        n += (int)ModelRegistry::instance().resolveChannelSlots(ch).size();
    return n;

}



/**
 * @brief 初始化设置页
 *
 * 从 config.json 读取配置并填充 UI（schema V2：一切按通道 + 按模型）：
 *   - 系统信息：平台、NPU核心数、视频接入方式、最大通道数
 *   - 视频通道：每路的 源地址 / 备注 / 启用 / 级联模型列表（可勾选可排序）
 *   - 模型管理：一行一个在用的模型库 id，展示使用它的视频流、报警类别、置信度与备注
 *   - 模型库：库内全部模型的 类别数 / 输入尺寸 / 使用视频流（未被使用者只在这里出现）
 *   - 电子围栏：围栏类别（单值，默认 person）+ 报警最小间隔秒数
 *   - 检测配置：全局置信度/NMS 阈值（真开关：随帧透传到 detect()，改完即时生效，
 *     每模型还可在模型管理表里覆盖置信度）
 *
 * 同时输出初始日志到运行日志面板
 */

/// 上面的说明块讲"装什么"，这里补一条"怎么插"：本函数第一件事就是把 pageSettings 的
/// 原控件整体搬进**各页签自己的滚动区**（顶部一条 QTabWidget + 每页一个 QScrollArea），
/// 此后**所有**分组框都必须经 settingsTabLayout(页签号) 插进对应页的内容布局里。
/// 直接 addWidget 到 pageSettings 自己的布局 = 钉在滚动区之外（不参与滚动、白占一屏高度），
/// 后面每个分组框都只 qWarning 一句就静默加不进来（看着像功能消失）。

void frmMain::initDebugPage()
{
    ConfigManager &cfg = ConfigManager::instance();

    // .ui 里这个提示还写着 13px 灰字，强光下基本看不见。按项目约定不改 .ui，
    // 在这里用主题令牌覆盖：21px 次要文字色，与全站字阶一致。
    if (ui->labAlarmHint) {
        ui->labAlarmHint->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_HINT));
    }
    // .ui 里这批中文标签还想按 13/20px 时代的最小宽度 120 排版，24px 下会截字。
    // 同样只在代码里抬下限，不改 .ui（本目录约定），也不设上限让布局按 sizeHint 长。
    for (const char *name : {"labNpuCores", "labCh1", "labCh2", "labCh3", "labCh4",
                             "labBoxThresh"}) {
        if (QLabel *label = findChild<QLabel *>(QString::fromLatin1(name))) {
            label->setMinimumWidth(160);
        }
    }

    // ========== 系统信息（固定值） ==========
    ui->labPlatformVal->setText("RK3588");
    ui->labNpuCoresVal->setText(QString::number(NPU_CORE_NUM));
    ui->labVideoInVal->setText("RTSP / V4L2");
    ui->labMaxChannelsVal->setText("4");

    // 系统信息分组框默认折叠：平台/NPU 核数/视频输入/最大通道数都是固定值，
    // 首屏不需要常驻占位（小屏放大字号后首屏更宝贵）。需要时点标题展开。
    ui->grpSystemInfo->setCheckable(true);
    ui->grpSystemInfo->setChecked(false);

    // ========== 为 pageSettings 加子标签：5 个页签，每页各自一个滚动区 ==========
    // 顶部使用 QTabWidget（不随内容滚动），每个页签页内各有一个 QScrollArea 独立滚动。
    // 样式由全局 QSS 的 QTabBar::tab 档提供（触屏 padding、ACCENT 选中描边）。
    {
        QVBoxLayout *pageSettingsLayout = qobject_cast<QVBoxLayout *>(ui->pageSettings->layout());
        if (pageSettingsLayout) {
            settingsTabs_ = new QTabWidget(ui->pageSettings);
            settingsTabs_->setTabPosition(QTabWidget::North);
            const QString kTabLabels[kTabCount] = {
                QStringLiteral("通道与检测"), QStringLiteral("模型"), QStringLiteral("报警规则"),
                QStringLiteral("服务链路"), QStringLiteral("运行日志")};
            QWidget *tabPages[kTabCount];
            for (int t = 0; t < kTabCount; ++t) {
                tabPages[t] = new QWidget;
                settingsTabs_->addTab(tabPages[t], kTabLabels[t]);
            }
            // 默认落最常用的"通道与检测"
            settingsTabs_->setCurrentIndex(kTabChannelDetect);

            // 每页：QWidget → QScrollArea（frameless + widgetResizable）→ 内容布局。
            // 除运行日志页外，尾部带 stretch：分组框一律插在 stretch 之前
            // （insertWidget(count-1)）。运行日志页**不留 stretch**、日志分组按
            // stretch=1 插入，日志区才会随页签一起长满；否则它会停在 12 行的下限上，
            // 下面留一大片空白（现场看起来像"日志只占半页"）。
            for (int t = 0; t < kTabCount; ++t) {
                QWidget *page = tabPages[t];
                QVBoxLayout *pageLayout = new QVBoxLayout(page);
                pageLayout->setContentsMargins(0, 0, 0, 0);
                pageLayout->setSpacing(0);

                QScrollArea *scrollArea = new QScrollArea(page);
                scrollArea->setWidgetResizable(true);
                scrollArea->setFrameShape(QFrame::NoFrame);
                scrollArea->setStyleSheet("QScrollArea { background: transparent; border: none; }");

                QWidget *scrollContent = new QWidget();
                scrollContent->setStyleSheet("background: transparent;");
                QVBoxLayout *contentLayout = new QVBoxLayout(scrollContent);
                contentLayout->setContentsMargins(0, 0, 0, 0);
                contentLayout->setSpacing(6);
                if (t != kTabLog)
                    contentLayout->addStretch();

                scrollArea->setWidget(scrollContent);
                pageLayout->addWidget(scrollArea);

                // 页签底部固定操作条：不随表单滚动，始终可见。
                // 设置项大多在修改时已自动落盘（各控件的 valueChanged/activated 直连
                // ConfigManager::save），所以这里不伪造 dirty 态，只提供状态提示 +
                // 「保存全部配置」兜底入口，避免用户滚到页底才发现无处可点。
                if (t != kTabLog) {
                    auto *footer = new QWidget(page);
                    footer->setObjectName(QStringLiteral("settingsFooter"));
                    footer->setStyleSheet(
                        QString("QWidget#settingsFooter{background:%1;border-top:1px solid %2;}")
                            .arg(theme::color(theme::PANEL), theme::color(theme::BORDER)));
                    auto *footerLayout = new QHBoxLayout(footer);
                    footerLayout->setContentsMargins(16, 6, 16, 6);
                    footerLayout->setSpacing(12);

                    auto *footerStatus =
                        new QLabel(QStringLiteral("设置项修改后会自动保存"), footer);
                    footerStatus->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_HINT));
                    footerLayout->addWidget(footerStatus, 1);

                    auto *btnSaveAll = new QPushButton(QStringLiteral("保存全部配置"), footer);
                    btnSaveAll->setMinimumWidth(190);
                    btnSaveAll->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
                    connect(btnSaveAll, &QPushButton::clicked, this, [this, footerStatus]() {
                        ConfigManager::instance().save();
                        footerStatus->setText(QStringLiteral("已保存 · %1")
                                                  .arg(QDateTime::currentDateTime()
                                                           .toString("HH:mm:ss")));
                        footerStatus->setStyleSheet(theme::text(theme::SUCCESS, theme::FS_HINT));
                        log("system", QStringLiteral("设置页：配置已手动保存"));
                    });
                    footerLayout->addWidget(btnSaveAll);

                    pageLayout->addWidget(footer);
                }

                settingsTabLayouts_[t] = contentLayout;
            }

            // 将 pageSettings 中已有的控件按对象名搬进对应页的内容布局。
            // 分组归属由这个 if 链决定。
            QLayoutItem *item;
            while ((item = pageSettingsLayout->takeAt(0)) != nullptr) {
                QWidget *w = item->widget();
                int tab = kTabChannelDetect;
                if (w == ui->grpSystemInfo || w == ui->grpModelInfo
                    || w == ui->grpDetectInfo || w == ui->grpAlarmConfig) {
                    tab = kTabChannelDetect;
                } else if (w == ui->grpLog) {
                    tab = kTabLog;
                }
                QVBoxLayout *target = settingsTabLayouts_[tab];
                if (w) {
                    // 运行日志页没有尾部 stretch，日志分组要给 stretch=1 才能长满；
                    // 其余页仍插在尾部 stretch 之前。
                    if (tab == kTabLog)
                        target->insertWidget(target->count(), w, 1);
                    else
                        target->insertWidget(target->count() - 1, w);
                } else if (item->layout()) {
                    target->insertLayout(target->count() - 1, item->layout());
                }
                delete item;
            }

            // ⚠ 搬运循环**之后**才把 QTabWidget 挂进 pageSettings 自己的布局：
            // 它必须经布局管理，否则只是 pageSettings 下的一个游离子件——不参与布局、
            // 停在左上角、只按 sizeHint 大小摆着，整页内容就全堆在那（2026-11-16 板端实测）。
            auto *settingsHeader = new QHBoxLayout;
            auto *back = new QPushButton(tr("‹  返回"), ui->pageSettings);
            back->setStyleSheet(theme::miniButton(theme::FIELD));
            connect(back, &QPushButton::clicked, this, [this] {
                ui->stackedWidget->setCurrentIndex(ui->pageSettings->property("returnPage").toInt());
            });
            auto *title = new QLabel(tr("调试设置"), ui->pageSettings);
            title->setStyleSheet(theme::text(theme::TEXT, theme::FS_CARD, true));
            settingsHeader->addWidget(back);
            settingsHeader->addSpacing(16);
            settingsHeader->addWidget(title);
            settingsHeader->addStretch();
            pageSettingsLayout->addLayout(settingsHeader);
            pageSettingsLayout->addWidget(settingsTabs_);
            settingsTabs_->addTab(createRecordingPage(), QStringLiteral("报警录像"));
        }
    }

    // ========== 界面主题（亮色默认 / 暗色可选，即时生效并持久化） ==========
    // 默认亮色：工地直射光下浅底深字对比更稳。暗色留给夜间/弱光值班。
    // 切换做三件事：写偏好 → 重生成全局 QSS → 把所有控件的内联样式归一化到新主题。
    {
        QGroupBox *themeGroup = new QGroupBox(QStringLiteral("界面主题"));
        themeGroup->setStyleSheet(theme::panel(theme::PANEL));
        auto *row = new QHBoxLayout(themeGroup);
        row->setContentsMargins(16, 12, 16, 12);
        row->setSpacing(16);

        auto *lightBtn = new QPushButton(QStringLiteral("亮色主题"));
        auto *darkBtn = new QPushButton(QStringLiteral("暗色主题"));
        for (QPushButton *b : {lightBtn, darkBtn}) {
            b->setCheckable(true);
            b->setMinimumWidth(220);
            b->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
            row->addWidget(b);
        }
        auto *exclusive = new QButtonGroup(themeGroup);
        exclusive->setExclusive(true);
        exclusive->addButton(lightBtn, 0);
        exclusive->addButton(darkBtn, 1);

        auto *hint = new QLabel(QStringLiteral("切换立即生效，选择保存在 data/ui_theme.ini"));
        hint->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_HINT));
        hint->setWordWrap(true);
        row->addWidget(hint, 1);

        auto syncButtons = [lightBtn, darkBtn]() {
            const bool light = theme::isLight();
            lightBtn->setChecked(light);
            darkBtn->setChecked(!light);
        };
        syncButtons();

        auto apply = [this, syncButtons](theme::Mode m) {
            theme::setMode(m);
            initStyle();                       // 全局 QSS + 调色板 + 导航取色
            QtHelper::rethemeWidgets(nullptr); // 内联样式（含本页按钮、弹窗、登录页）
            syncButtons();
            log(QStringLiteral("system"),
                m == theme::Mode::Light ? QStringLiteral("界面主题：亮色")
                                        : QStringLiteral("界面主题：暗色"));
        };
        connect(lightBtn, &QPushButton::clicked, this,
                [apply]() { apply(theme::Mode::Light); });
        connect(darkBtn, &QPushButton::clicked, this,
                [apply]() { apply(theme::Mode::Dark); });

        if (QVBoxLayout *tab = settingsTabLayout(kTabChannelDetect))
            tab->insertWidget(tab->count() - 1, themeGroup);   // 沉底，不占首屏
    }

    // 系统信息分组同样移到页签最下方（与界面主题并列沉底）
    if (ui->grpSystemInfo) {
        if (QVBoxLayout *tab = settingsTabLayout(kTabChannelDetect)) {
            tab->removeWidget(ui->grpSystemInfo);
            tab->insertWidget(tab->count() - 1, ui->grpSystemInfo);
        }
    }

    // 运行日志至少 12 行。这个下限**只能写在它自己的样式表里**：皮肤层
    // `QTextEdit{min-height:42px;padding:6px 10px;border:1px}` 对 QSS 是"声明即赋值"，
    // initStyle() 重新 polish 时会把 setMinimumHeight(288) 直接改写成 42+12+2=56，
    // 于是日志塌成两三条、整页看起来像叠在一起。组件自身样式表优先级高于皮肤层，
    // 274 = 288 − 竖向 padding 12 − 上下边框 2（padding/边框来自皮肤层，不在这里重复声明）。
    ui->textBrowserLog->setStyleSheet(
        QString("QTextBrowser { min-height:%1px; }").arg(kLogMinLines * kLogLineH - 14));

    // ========== 视频通道（config 的 video.channels，下标即通道号） ==========
    // 模型路径/标签文件/输入尺寸/模型类型四行隐藏：路径与标签由 model/library 解析。
    for (int i = 0; i < 4; ++i) {
        // 四颗源地址手填框隐藏，选流由下拉负责。
        // 先 removeWidget 再 hide：留在网格里的那一格会同时被两颗控件占着，
        // 单元格的尺寸要按两者一起算，几何上不如干脆摘干净。
        QLineEdit *chEdit = channelSourceEdit(i);
        ui->gridLayout_model->removeWidget(chEdit);
        chEdit->setVisible(false);
    }
    for (QWidget *w : {static_cast<QWidget *>(ui->labModelPath),
                       static_cast<QWidget *>(ui->lineEditModelPath),
                       static_cast<QWidget *>(ui->btnBrowseModel),
                       static_cast<QWidget *>(ui->labLabelPath),
                       static_cast<QWidget *>(ui->lineEditLabelPath),
                       static_cast<QWidget *>(ui->btnBrowseLabel),
                       static_cast<QWidget *>(ui->labInputSize),
                       static_cast<QWidget *>(ui->labInputSizeVal),
                       static_cast<QWidget *>(ui->labModelType),
                       static_cast<QWidget *>(ui->labModelTypeVal),
                       static_cast<QWidget *>(ui->labClassNum),
                       static_cast<QWidget *>(ui->labClassNumVal)}) {
        w->setVisible(false);
    }
    if (QGroupBox *grp = qobject_cast<QGroupBox *>(ui->gridLayout_model->parentWidget()))
        grp->setTitle("视频通道");

    // ========== 检测配置（从 config.json 读取） ==========
    // 触屏够得着的最低值必须就是安全下限：不钉这一颗，长按 ▼ 能一路按到 0.00，
    // 而阈值归 0 会让量化模型的后处理预筛整体失效（见 ConfigManager::setConfThreshold）。
    ui->spinBoxConfThresh->setMinimum(0.05);
    // 初值必须屏蔽信号：这两颗 spinbox 的 valueChanged 会 setConfThreshold + save()，
    // 而 save() 是持锁把整份 JSON 截断重写（非原子）。.ui 里的默认值是 0.25、板上的
    // 实际值是 0.30，于是"开机进设置页"本身就会白写两次盘——崩溃时机不巧就损坏配置。
    ui->spinBoxConfThresh->blockSignals(true);
    ui->spinBoxNmsThresh->blockSignals(true);
    ui->spinBoxConfThresh->setValue(cfg.confThreshold());
    ui->spinBoxNmsThresh->setValue(cfg.nmsThreshold());
    ui->spinBoxConfThresh->blockSignals(false);
    ui->spinBoxNmsThresh->blockSignals(false);
    // 类别数量 / 输入尺寸 / 模型类型由每个模型库条目提供（见"模型库管理"表）。
    // 推理线程数 = 各通道解析出的模型数之和。
    ui->labThreadsVal->setText(QString("%1 路（Σ各通道模型）").arg(configuredTaskCount()));

    // ========== 每路：选流下拉 + 备注 + 启用开关 + 级联模型 + 清空 ==========
    {
        QGridLayout *gl = ui->gridLayout_model;   // 现有通道所在的分组框网格
        for (int i = 0; i < 4; ++i) {
            // 隐藏「浏览/视频流库」按钮，建流入口统一为「视频流管理…」。
            if (QPushButton *libBtn = findChild<QPushButton *>(
                    QStringLiteral("btnBrowseCh%1").arg(i + 1))) {
                libBtn->setVisible(false);
            }

            // 选流下拉放在手填框所在的网格位置。
            // 下拉展示注册表中的流条目，完整参数在「视频流管理」中查看。
            QComboBox *sourceCombo = new QComboBox;
            sourceCombo->setMinimumWidth(300);   // 与原手填框同宽，整行几何不动
            theme::makeComboTouch(sourceCombo);  // 弹层行高抬到触屏档，否则选项要点歪
            chSourceCombo_[i] = sourceCombo;
            gl->addWidget(sourceCombo, i, 1);
            connect(sourceCombo, QOverload<int>::of(&QComboBox::activated), this,
                    [this, i]() { applyChannelSourceChoice(i); });

            // 备注输入框（编辑完自动保存）
            chNoteEdit_[i] = new QLineEdit(cfg.channelNote(i));
            chNoteEdit_[i]->setPlaceholderText("备注");
            chNoteEdit_[i]->setMaximumWidth(260);   // 180→260：内边距抬到 T2 后留给文字的宽度
            chNoteEdit_[i]->setStyleSheet(theme::field());
            connect(chNoteEdit_[i], &QLineEdit::editingFinished, this, [this, i]() {
                ConfigManager::instance().setChannelNote(i, chNoteEdit_[i]->text().trimmed());
                ConfigManager::instance().save();
            });
            gl->addWidget(chNoteEdit_[i], i, 3);

            // 启用开关：即时生效——停用即停本路，启用即按当前源地址重开本路
            // 皮肤层对 QCheckBox 只有 ::indicator 尺寸、没有整件高度档，所以这里必须自己抬：
            // 实测 87x42 = 4.7mm 低于 6mm 下限，而它决定的是"这一路跑不跑检测"。
            QCheckBox *enableBox = new QCheckBox("启用");
            enableBox->setChecked(cfg.channelEnabled(i));
            enableBox->setMinimumHeight(theme::TOUCH_FIELD_H);
            enableBox->setStyleSheet(theme::text(theme::TEXT, theme::FS_BODY));
            connect(enableBox, &QCheckBox::toggled, this, [this, i](bool on) {
                ConfigManager &c = ConfigManager::instance();
                c.setChannelEnabled(i, on);
                c.save();
                log("system", QString("通道%1 已%2").arg(i + 1).arg(on ? "启用" : "停用"));
                applyChannelConfigNow(i);
                // 停用即不再显示围栏：刷新一次快照，fenceChanged 会驱动各通道
                // overlay 重读（channelFence 已按 enabled 过滤，停用路当场擦干净）。
                geofence::FenceManager::instance().refreshFromStores();
            });
            gl->addWidget(enableBox, i, 4);

            // 开启功能：入口放在通道设置里，改的是该通道引用流的 features。
            // 一条流被多路引用时，任一入口的修改对这几路一起生效（流是能力的唯一载体）。
            QPushButton *featureBtn = new QPushButton;
            featureBtn->setMinimumWidth(120);
            featureBtn->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
            connect(featureBtn, &QPushButton::clicked, this,
                    [this, i]() { openChannelFeaturesDialog(i); });
            chFeatureBtn_[i] = featureBtn;
            gl->addWidget(featureBtn, i, 5);

            // 清空按钮：撤掉本路的流引用 + 内联地址 + 备注，并立刻停本路
            QPushButton *clearBtn = new QPushButton("清空");
            clearBtn->setMinimumWidth(88);
            clearBtn->setStyleSheet(theme::mainButton(theme::DANGER));
            connect(clearBtn, &QPushButton::clicked, this, [this, i]() {
                chNoteEdit_[i]->clear();
                ConfigManager &c = ConfigManager::instance();
                // 引用与内联两个键一起清：setChannelSource("") 内部已顺带清 source_id，
                // 这里再写一次是不让"清空"这个动作依赖那条实现细节。
                c.setChannelSourceId(i, QString());
                c.setChannelSource(i, "");
                c.setChannelNote(i, "");
                c.save();
                log("system", QString("通道%1 视频流引用与备注已清空").arg(i + 1));
                refreshChannelSourceCombos();
                refreshChannelFeatureButtons();
                // 清完就重开本路：只改配置不停流，画面还在跑刚才那条引用，
                // 现场会以为"清空没生效"。
                applyChannelConfigNow(i);
            });
            gl->addWidget(clearBtn, i, 6);
        }

        // 视频流注册表入口：一条流可以被多路同时引用，它不属于任何一行通道，
        // 所以单独占一行放在四路下面（跨"标签 + 下拉"两列，不动既有列宽）。
        QPushButton *streamMgrBtn = new QPushButton("视频流管理…");
        streamMgrBtn->setMinimumWidth(140);
        streamMgrBtn->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
        connect(streamMgrBtn, &QPushButton::clicked, this, [this]() { openStreamManager(); });
        const int toolsRow = gl->rowCount();
        gl->addWidget(streamMgrBtn, toolsRow, 0, 1, 2);
        auto *scan = new QPushButton("搜索摄像机");
        scan->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
        connect(scan, &QPushButton::clicked, ui->lab1, &frmVideoWindow::startScanDialog);
        gl->addWidget(scan, toolsRow, 2, 1, 2);

        // 灌数据放在四颗下拉都建好之后：refresh 会按当前 config 把每路选中项摆对，
        // 期间全程屏蔽信号，不会在这里就触发一次重开流。
        refreshChannelSourceCombos();
        refreshChannelFeatureButtons();
    }

    // ========== 任务模型 + 模型库（都在"模型"页签） ==========
    // 任务模型只配每个任务绑定的模型/报警类别/置信度，模型库列全部模型；顺序保持任务 → 库。
    initTaskConfigUi();
    initModelLibraryUi();

    // ========== 围栏配置区（独立于级联） ==========
    initGeofenceUi();

    // ========== 登高守护配置区（跨槽几何判定 + 状态机） ==========
    initLadderGuardUi();
    initFireGuardUi();

    // ========== 隐藏全局报警控件，报警类别按模型配置（见"模型参数"表） ==========
    if (ui->editAlarmClasses) ui->editAlarmClasses->setVisible(false);
    if (ui->btnSaveAlarmClasses) ui->btnSaveAlarmClasses->setVisible(false);
    if (ui->labAlarmHint) ui->labAlarmHint->setVisible(false);
    if (ui->labAlarmClasses) ui->labAlarmClasses->setVisible(false);
    if (ui->grpAlarmConfig) ui->grpAlarmConfig->setVisible(false);

    // ========== 报警上报 WebSocket（本机连出去） ==========
    {
        QGroupBox *grpWs = new QGroupBox("报警上报 WebSocket");
        grpWs->setStyleSheet(QString("QGroupBox{font-size:%1px; font-weight:bold;}"
                                     "QLabel{font-size:%2px;}"
                                     "QLineEdit{font-size:%2px;}"
                                     "QPushButton{font-size:%2px;}")
                                 .arg(theme::FS_CARD)
                                 .arg(theme::FS_BODY));
        QGridLayout *glWs = new QGridLayout(grpWs);
        glWs->setHorizontalSpacing(10);
        glWs->setVerticalSpacing(6);

        // 服务器地址
        QLabel *labWsUrl = new QLabel("服务器地址:");
        labWsUrl->setMinimumWidth(150);
        glWs->addWidget(labWsUrl, 0, 0);

        wsUrlEdit_ = new QLineEdit();
        wsUrlEdit_->setPlaceholderText("ws://192.168.x.x:port");
        wsUrlEdit_->setText(cfg.wsServerUrl());
        wsUrlEdit_->setStyleSheet(theme::field(theme::PANEL));
        glWs->addWidget(wsUrlEdit_, 0, 1, 1, 2);

        QPushButton *btnWsSave = new QPushButton("保存");
        btnWsSave->setMinimumWidth(88);   // 上限 60 会在新 padding 下截字，改给下限
        btnWsSave->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
        glWs->addWidget(btnWsSave, 0, 3);

        // 连接状态
        QLabel *labWsStatus = new QLabel("连接状态:");
        glWs->addWidget(labWsStatus, 1, 0);

        wsStatusLabel_ = new QLabel("未连接");
        wsStatusLabel_->setStyleSheet(QString("color:%1;").arg(theme::color(theme::DANGER)));
        glWs->addWidget(wsStatusLabel_, 1, 1);

        wsConnectBtn_ = new QPushButton("连接");
        wsConnectBtn_->setMinimumWidth(88);
        wsConnectBtn_->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
        glWs->addWidget(wsConnectBtn_, 1, 3);

        // 保存按钮
        connect(btnWsSave, &QPushButton::clicked, this, [this]() {
            QString url = wsUrlEdit_->text().trimmed();
            ConfigManager &c = ConfigManager::instance();
            c.setWsServerUrl(url);
            c.save();
            log("system", QString("WebSocket 服务器地址已保存: %1").arg(url.isEmpty() ? "(空)" : url));
            // 重新连接
            WsClient::instance().stop();
            if (!url.isEmpty()) {
                WsClient::instance().start();
            }
        });

        // 连接/断开按钮
        connect(wsConnectBtn_, &QPushButton::clicked, this, [this]() {
            if (WsClient::instance().isConnected()) {
                WsClient::instance().stop();
                wsStatusLabel_->setText("未连接");
                wsStatusLabel_->setStyleSheet(QString("color:%1;").arg(theme::color(theme::DANGER)));
                wsConnectBtn_->setText("连接");
                log("system", "WebSocket: 手动断开连接");
            } else {
                QString url = wsUrlEdit_->text().trimmed();
                if (url.isEmpty()) {
                    log("warning", "WebSocket: 请先配置服务器地址");
                    return;
                }
                ConfigManager &c = ConfigManager::instance();
                c.setWsServerUrl(url);
                c.save();
                WsClient::instance().start();
            }
        });

        // WebSocket 信号 -> 更新状态
        connect(&WsClient::instance(), &WsClient::connected, this, [this]() {
            wsStatusLabel_->setText("已连接");
            wsStatusLabel_->setStyleSheet(QString("color:%1;").arg(theme::color(theme::SUCCESS)));
            wsConnectBtn_->setText("断开连接");
        });
        connect(&WsClient::instance(), &WsClient::disconnected, this, [this]() {
            wsStatusLabel_->setText("未连接");
            wsStatusLabel_->setStyleSheet(QString("color:%1;").arg(theme::color(theme::DANGER)));
            wsConnectBtn_->setText("连接");
        });

        // 流列表展示
        connect(&WsClient::instance(), &WsClient::streamsReceived, this,
            [this](const QJsonArray &streams) {
                log("system", QString("收到 %1 路视频流:").arg(streams.size()));
                for (const auto &s : streams) {
                    QJsonObject obj = s.toObject();
                    log("info", QString("  通道%1: %2 (%3)")
                        .arg(obj["stream_id"].toString())
                        .arg(obj["name"].toString())
                        .arg(obj["url"].toString()));
                }
            });

        // 放进"服务链路"页的内容布局，和围栏分组同一个写法。
        // 分组框必须插进服务链路页的内容布局，才能随页签滚动。
        QVBoxLayout *contentLayout = settingsTabLayout(kTabServices);
        if (contentLayout) {
            contentLayout->insertWidget(contentLayout->count() - 1, grpWs);
        } else {
            qWarning() << "initDebugPage: 找不到服务链路页布局，WebSocket 分组未加入";
            grpWs->deleteLater();
        }
    }

    // ========== Pad 服务端（WS 入站 8900） ==========
    // 本分组配置 Pad 连入的 WS 服务端（pad_server）。
    // 「保存并应用」写配置后停服再起服，端口变更需要重启监听器；已连的 Pad 会自行重连。
    {
        QGroupBox *grpPad = new QGroupBox("Pad 服务端");
        grpPad->setStyleSheet(QString("QGroupBox{font-size:%1px; font-weight:bold;}"
                                      "QLabel{font-size:%2px;}"
                                      "QLineEdit{font-size:%2px;}"
                                      "QSpinBox{font-size:%2px;}"
                                      "QPushButton{font-size:%2px;}")
                                  .arg(theme::FS_CARD)
                                  .arg(theme::FS_BODY));
        QGridLayout *glPad = new QGridLayout(grpPad);
        glPad->setHorizontalSpacing(10);
        glPad->setVerticalSpacing(6);

        auto *chkEnabled = new QCheckBox("启用 Pad WS 服务端");
        chkEnabled->setChecked(cfg.padServerEnabled());
        glPad->addWidget(chkEnabled, 0, 0, 1, 2);

        auto *labStatus = new QLabel;
        glPad->addWidget(labStatus, 0, 2, 1, 2);

        auto *spinPort = new QSpinBox;
        spinPort->setRange(1024, 65535);
        spinPort->setValue(cfg.padServerPort());
        glPad->addWidget(new QLabel("端口:"), 1, 0);
        glPad->addWidget(spinPort, 1, 1);
        auto *labPortHint = new QLabel("本口：Pad 连进来收报警推送 ws://本机IP:端口");
        labPortHint->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_BODY));
        glPad->addWidget(labPortHint, 1, 2, 1, 2);

        auto *editPath = new QLineEdit(cfg.padServerPath());
        editPath->setPlaceholderText("/");
        glPad->addWidget(new QLabel("WS 路径:"), 2, 0);
        glPad->addWidget(editPath, 2, 1);
        auto *labPathHint = new QLabel("只进日志，不用于筛连接");
        labPathHint->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_BODY));
        glPad->addWidget(labPathHint, 2, 2, 1, 2);

        auto *editDevice = new QLineEdit(cfg.padServerDeviceId());
        editDevice->setPlaceholderText("空 = 按 /etc/machine-id 派生");
        glPad->addWidget(new QLabel("设备 ID:"), 3, 0);
        glPad->addWidget(editDevice, 3, 1, 1, 3);

        auto *editMedia = new QLineEdit(cfg.padServerMediaBaseUrl());
        editMedia->setPlaceholderText("空 = 自动：本机对外 IP + 媒体端口（默认 8090）");
        glPad->addWidget(new QLabel("媒体地址前缀:"), 4, 0);
        glPad->addWidget(editMedia, 4, 1);
        auto *labMediaHint = new QLabel("图片、片段、处置照片的下载地址都由它拼");
        labMediaHint->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_BODY));
        glPad->addWidget(labMediaHint, 4, 2, 1, 2);

        auto *spinSync = new QSpinBox;
        spinSync->setRange(1, 5000);
        spinSync->setValue(cfg.padServerSyncLimit());
        glPad->addWidget(new QLabel("单次同步上限:"), 5, 0);
        glPad->addWidget(spinSync, 5, 1);
        auto *labSyncHint = new QLabel("一次 sync_result 最多几条");
        labSyncHint->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_BODY));
        glPad->addWidget(labSyncHint, 5, 2, 1, 2);

        auto *btnApply = new QPushButton("保存并应用");
        btnApply->setMinimumWidth(160);
        btnApply->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
        glPad->addWidget(btnApply, 6, 3);

        auto refreshStatus = [labStatus, chkEnabled]() {
            const bool running = pad::PadWsServer::instance().running();
            if (!chkEnabled->isChecked()) {
                labStatus->setText("已停用");
                labStatus->setStyleSheet(QString("color:%1;").arg(theme::color(theme::DANGER)));
            } else if (running) {
                labStatus->setText(QString("监听中 0.0.0.0:%1")
                                       .arg(ConfigManager::instance().padServerPort()));
                labStatus->setStyleSheet(QString("color:%1;").arg(theme::color(theme::SUCCESS)));
            } else {
                labStatus->setText("未监听");
                labStatus->setStyleSheet(QString("color:%1;").arg(theme::color(theme::DANGER)));
            }
        };
        refreshStatus();

        connect(btnApply, &QPushButton::clicked, this,
                [this, chkEnabled, spinPort, editPath, editDevice, editMedia, spinSync,
                 refreshStatus]() {
                    ConfigManager &c = ConfigManager::instance();
                    c.setPadServerEnabled(chkEnabled->isChecked());
                    c.setPadServerPort(spinPort->value());
                    c.setPadServerPath(editPath->text());
                    c.setPadServerDeviceId(editDevice->text());
                    c.setPadServerMediaBaseUrl(editMedia->text());
                    c.setPadServerSyncLimit(spinSync->value());
                    c.save();
                    // 先停再起：start() 在已监听时是幂等的（直接返回 true），
                    // 不停一下换端口就等于没换。已连的 Pad 会被断开，它会自己重连。
                    pad::PadWsServer::instance().stop();
                    QString err;
                    bool ok = false;
                    if (chkEnabled->isChecked()) {
                        ok = startPadServerFromConfig(&err);
                    }
                    refreshStatus();
                    if (!chkEnabled->isChecked()) {
                        log("system", "Pad 服务端已停用（配置已保存）");
                    } else if (ok) {
                        log("system", QString("Pad 服务端已按新配置监听 0.0.0.0:%1%2")
                                          .arg(c.padServerPort()).arg(c.padServerPath()));
                    } else {
                        log("warning", QString("Pad 服务端没起来：%1").arg(err));
                    }
                });

        QVBoxLayout *padContent = settingsTabLayout(kTabServices);
        if (padContent) {
            padContent->insertWidget(padContent->count() - 1, grpPad);
        } else {
            qWarning() << "initDebugPage: 找不到服务链路页布局，Pad 服务端分组未加入";
            grpPad->deleteLater();
        }
    }

    // ========== Pad HTTP 服务端（/api/ 入站 8899，v1 §4~§7） ==========
    // 本分组配置 Pad HTTP `/api/` 写接口（处置/误报/已读 + 围栏增删改）。
    // 正文上限覆盖处置附带的 0~5 张照片；围栏画面开关控制下发时是否渲染生效画面。
    // 「保存并应用」写配置后停服、重装路由再起服，使 ctx 中的配置生效。
    {
        QGroupBox *grpHttp = new QGroupBox("Pad HTTP 服务端");
        grpHttp->setStyleSheet(QString("QGroupBox{font-size:%1px; font-weight:bold;}"
                                       "QLabel{font-size:%2px;}"
                                       "QCheckBox{font-size:%2px;}"
                                       "QSpinBox{font-size:%2px;}"
                                       "QPushButton{font-size:%2px;}")
                                   .arg(theme::FS_CARD)
                                   .arg(theme::FS_BODY));
        QGridLayout *glHttp = new QGridLayout(grpHttp);
        glHttp->setHorizontalSpacing(10);
        glHttp->setVerticalSpacing(6);

        auto *chkHttpEnabled = new QCheckBox("启用 Pad HTTP /api/ 面（明文零鉴权，可写）");
        chkHttpEnabled->setChecked(cfg.padHttpEnabled());
        glHttp->addWidget(chkHttpEnabled, 0, 0, 1, 2);

        auto *labHttpStatus = new QLabel;
        glHttp->addWidget(labHttpStatus, 0, 2, 1, 2);

        auto *spinHttpPort = new QSpinBox;
        spinHttpPort->setRange(1024, 65535);
        spinHttpPort->setValue(cfg.padHttpPort());
        glHttp->addWidget(new QLabel("端口:"), 1, 0);
        glHttp->addWidget(spinHttpPort, 1, 1);
        auto *labHttpPortHint = new QLabel("本口：Pad 写入接口 http://本机IP:端口/api/");
        labHttpPortHint->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_BODY));
        glHttp->addWidget(labHttpPortHint, 1, 2, 1, 2);

        auto *spinBody = new QSpinBox;
        spinBody->setRange(1, 100);
        spinBody->setValue(cfg.padHttpMaxBodyMb());
        glHttp->addWidget(new QLabel("正文上限 MB:"), 2, 0);
        glHttp->addWidget(spinBody, 2, 1);
        auto *labBodyHint = new QLabel("处置提交最多带 5 张照片，每张 5MB，再加余量");
        labBodyHint->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_BODY));
        glHttp->addWidget(labBodyHint, 2, 2, 1, 2);

        auto *chkFenceFrame = new QCheckBox("围栏下发时渲染一张生效画面 PNG，给 Pad 一个可点开的地址");
        chkFenceFrame->setChecked(cfg.padHttpFenceFrames());
        glHttp->addWidget(chkFenceFrame, 3, 0, 1, 4);

        auto *chkExposeCred = new QCheckBox("liveUrl 保留视频源口令（默认剥掉）");
        chkExposeCred->setChecked(cfg.padHttpExposeStreamCredentials());
        glHttp->addWidget(chkExposeCred, 4, 0, 1, 4);

        auto *btnHttpApply = new QPushButton("保存并应用");
        btnHttpApply->setMinimumWidth(160);
        btnHttpApply->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
        glHttp->addWidget(btnHttpApply, 5, 3);

        auto refreshHttpStatus = [labHttpStatus, chkHttpEnabled]() {
            const bool running = pad::PadHttpServer::instance().running();
            if (!chkHttpEnabled->isChecked()) {
                labHttpStatus->setText("已停用");
                labHttpStatus->setStyleSheet(QString("color:%1;").arg(theme::color(theme::DANGER)));
            } else if (running) {
                labHttpStatus->setText(QString("监听中 0.0.0.0:%1（%2 条路由，已连 %3）")
                                           .arg(ConfigManager::instance().padHttpPort())
                                           .arg(pad::PadHttpServer::instance().routeCount())
                                           .arg(pad::PadHttpServer::instance().clientCount()));
                labHttpStatus->setStyleSheet(QString("color:%1;").arg(theme::color(theme::SUCCESS)));
            } else {
                labHttpStatus->setText("未监听");
                labHttpStatus->setStyleSheet(QString("color:%1;").arg(theme::color(theme::DANGER)));
            }
        };
        refreshHttpStatus();

        connect(btnHttpApply, &QPushButton::clicked, this,
                [this, chkHttpEnabled, spinHttpPort, spinBody, chkFenceFrame, chkExposeCred,
                 refreshHttpStatus]() {
                    ConfigManager &c = ConfigManager::instance();
                    c.setPadHttpEnabled(chkHttpEnabled->isChecked());
                    c.setPadHttpPort(spinHttpPort->value());
                    c.setPadHttpMaxBodyMb(spinBody->value());
                    c.setPadHttpFenceFrames(chkFenceFrame->isChecked());
                    c.setPadHttpExposeStreamCredentials(chkExposeCred->isChecked());
                    c.save();
                    // 先停再起：start() 在已监听时幂等返回 true，不停一下换口等于没换。
                    // 停的顺序也在装路由之前——registerPadHttpRoutes 只换表不影响监听，
                    // 但放在 stop 之后起，读到的就是"这一套配置 + 这一张路由表"。
                    pad::PadHttpServer::instance().stop();
                    QString err;
                    bool ok = false;
                    if (chkHttpEnabled->isChecked())
                        ok = startPadHttpFromConfig(&err);
                    refreshHttpStatus();
                    if (!chkHttpEnabled->isChecked()) {
                        log("system", "Pad HTTP 面已停用（配置已保存，端口不再监听）");
                    } else if (ok) {
                        log("system", QString("Pad HTTP 面已按新配置监听 0.0.0.0:%1/api/（路由已重装）")
                                          .arg(c.padHttpPort()));
                    } else {
                        log("warning", QString("Pad HTTP 面没起来：%1").arg(err));
                    }
                });

        QVBoxLayout *httpContent = settingsTabLayout(kTabServices);
        if (httpContent) {
            httpContent->insertWidget(httpContent->count() - 1, grpHttp);
        } else {
            qWarning() << "initDebugPage: 找不到服务链路页布局，Pad HTTP 面分组未加入";
            grpHttp->deleteLater();
        }
    }

    // ========== 初始日志（带颜色） ==========
    log("system", "系统启动");
    log("system", "平台: RK3588, NPU核心数: " + QString::number(NPU_CORE_NUM));
    log("system", "视频解码器初始化完成");
    log("system", QString("推理任务: %1 路（每个模型一个线程）").arg(configuredTaskCount()));

    // 各通道级联模型（路径由 model/library 解析，这里只列库 id 便于现场核对）
    for (int ch = 0; ch < cfg.channelCount(); ++ch) {
        const QStringList ids = cfg.channelEffectiveModelIds(ch);
        log("info", QString("通道%1 模型: %2")
                .arg(ch + 1)
                .arg(ids.isEmpty() ? "(未配置，回退库内默认模型)" : ids.join(" → ")));
    }

    // 围栏配置信息
    {
        auto &fm = geofence::FenceManager::instance();
        // 报警规则由每个形状的角色决定，一条通道可同时有禁区与岗区域，这里输出形状清点。
        int forbidden = 0, workzone = 0, channels = 0;
        for (int ch = 0; ch < cfg.channelCount(); ++ch) {
            if (!fm.hasFence(ch)) continue;
            channels++;
            const geofence::ChannelFence cf = fm.channelFence(ch);
            for (const auto &sh : cf.shapes) {
                if (sh.role == geofence::FenceRole::Workzone) workzone++;
                else forbidden++;
            }
        }
        log("fence", QString("围栏配置: 启用=%1, 围栏类别=%2, 最小间隔=%3秒, "
                             "有围栏通道=%4个, 禁区=%5个, 岗区域=%6个")
            .arg(fm.enabled() ? "是" : "否")
            .arg(cfg.geofenceAlarmClass())
            .arg(cfg.geofenceThrottleSeconds())
            .arg(channels).arg(forbidden).arg(workzone));
    }
}


QVBoxLayout *frmMain::settingsTabLayout(int tabIndex) const
{
    if (tabIndex < 0 || tabIndex >= kTabCount || !settingsTabLayouts_[tabIndex])
        return nullptr;
    return settingsTabLayouts_[tabIndex];
}

void frmMain::on_spinBoxConfThresh_valueChanged(double value)
{
    ConfigManager &cfg = ConfigManager::instance();
    if (qFuzzyCompare(cfg.confThreshold(), value))
        return;
    cfg.setConfThreshold(value);
    cfg.save();
    log("system", QString("置信度阈值已更新: %1").arg(cfg.confThreshold(), 0, 'f', 2));
    applyGlobalThresholdNow();
}

/**
 * @brief NMS 阈值变化槽
 * @brief 同上：只有全局一档（NMS 是跨模型的 IoU 合并口径，每模型再配一列不值）。
 */
void frmMain::on_spinBoxNmsThresh_valueChanged(double value)
{
    ConfigManager &cfg = ConfigManager::instance();
    if (qFuzzyCompare(cfg.nmsThreshold(), value))
        return;
    cfg.setNmsThreshold(value);
    cfg.save();
    log("system", QString("NMS阈值已更新: %1").arg(cfg.nmsThreshold(), 0, 'f', 2));
    applyGlobalThresholdNow();
}

// 独立保存，只在配置发生变化时重开已启用的通道。
QWidget *frmMain::createRecordingPage()
{
    auto *page = new QWidget;
    auto *root = new QVBoxLayout(page);
    auto *panel = new QGroupBox("报警录像");
    panel->setMaximumWidth(1060);
    root->addStretch(1);
    root->addWidget(panel, 0, Qt::AlignHCenter);
    root->addStretch(2);
    auto *column = new QVBoxLayout(panel);
    column->setContentsMargins(48, 46, 48, 36);
    column->setSpacing(26);
    auto *toggle = new QHBoxLayout;
    auto *enabled = new QPushButton("开启");
    auto *disabled = new QPushButton("关闭");
    auto *group = new QButtonGroup(panel);
    for (auto *button : {enabled, disabled}) {
        button->setCheckable(true);
        button->setMinimumWidth(360);
        group->addButton(button);
        toggle->addWidget(button);
    }
    (ConfigManager::instance().recordingEnabled() ? enabled : disabled)->setChecked(true);
    column->addLayout(toggle);
    auto *grid = new QGridLayout;
    grid->setSpacing(16);
    column->addLayout(grid);
    auto addSeconds = [=](int row, const QString &label, int minimum, int value) {
        auto *seconds = new QSpinBox;
        seconds->setRange(minimum, 30);
        seconds->setValue(value);
        seconds->setReadOnly(true);
        seconds->setFocusPolicy(Qt::NoFocus);
        seconds->setButtonSymbols(QAbstractSpinBox::NoButtons);
        seconds->setSuffix(" 秒");
        seconds->setAlignment(Qt::AlignCenter);
        seconds->setMinimumWidth(200);
        seconds->setMinimumHeight(theme::TOUCH_MAIN_H);
        grid->addWidget(new QLabel(label), row, 0);
        grid->addWidget(seconds, row, 2);
        for (int delta : {-1, 1}) {
            auto *button = new QPushButton(delta < 0 ? "减一秒" : "加一秒");
            button->setObjectName(QString("clipStep_%1_%2").arg(row).arg(delta));
            button->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
            button->setMinimumWidth(164);
            button->setAutoRepeat(true);
            button->setAutoRepeatDelay(550);
            button->setAutoRepeatInterval(160);
            connect(button, &QPushButton::clicked, seconds, [=] {
                seconds->setValue(seconds->value() + delta);
            });
            grid->addWidget(button, row, 2 + delta);
        }
        return seconds;
    };
    const auto window = ConfigManager::instance().clipWindow();
    auto *pre = addSeconds(0, "报警前时长", 0, window.pre);
    auto *post = addSeconds(1, "报警后时长", 1, window.post);
    grid->setColumnStretch(2, 1);
    auto *summary = new QLabel;
    column->addWidget(summary);
    auto *actions = new QHBoxLayout;
    auto *reset = new QPushButton("恢复默认");
    auto *save = new QPushButton("保存录像设置");
    reset->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
    save->setStyleSheet(theme::mainButton(theme::ACCENT));
    actions->addWidget(reset, 1);
    actions->addSpacing(24);
    actions->addWidget(save, 2);
    column->addLayout(actions);
    column->addStretch();
    auto refresh = [=] {
        const bool on = enabled->isChecked();
        enabled->setStyleSheet(theme::mainButton(on ? theme::ACCENT : theme::FIELD));
        disabled->setStyleSheet(theme::mainButton(on ? theme::FIELD : theme::ACCENT));
        summary->setText(on ? QString("录像总时长 %1 秒").arg(pre->value() + post->value())
                            : QStringLiteral("关闭后不保存新的报警录像"));
        for (int i : {0, 1}) {
            auto *box = i ? post : pre;
            box->setEnabled(enabled->isChecked());
            grid->itemAtPosition(i, 1)->widget()->setEnabled(enabled->isChecked() && box->value() > box->minimum());
            grid->itemAtPosition(i, 3)->widget()->setEnabled(enabled->isChecked() && box->value() < box->maximum());
        }
    };
    for (auto *box : {pre, post})
        connect(box, QOverload<int>::of(&QSpinBox::valueChanged), page, refresh);
    connect(enabled, &QPushButton::toggled, page, refresh);
    refresh();
    connect(reset, &QPushButton::clicked, page, [=] {
        enabled->setChecked(true);
        pre->setValue(3);
        post->setValue(2);
        refresh();
    });
    connect(save, &QPushButton::clicked, page, [=] {
        auto &config = ConfigManager::instance();
        const auto old = config.clipWindow();
        if (old.pre == pre->value() && old.post == post->value()
            && enabled->isChecked() == config.recordingEnabled()) {
            refresh();
            return;
        }
        if (QtHelper::askConfirm(this, "保存录像设置", "保存后将重新连接视频，监控会短暂中断。继续？") != QMessageBox::Ok)
            return;
        if (!config.saveRecording(enabled->isChecked(), pre->value(), post->value())) {
            summary->setText("保存失败，请检查存储空间");
            return;
        }
        for (int i = 0; i < 4; ++i)
            if (config.channelEnabled(i)) applyChannelConfigNow(i);
        summary->setText(enabled->isChecked()
            ? QString("已保存，录像总时长 %1 秒").arg(pre->value() + post->value())
            : QStringLiteral("已保存，报警录像已关闭"));
    });
    return page;
}
