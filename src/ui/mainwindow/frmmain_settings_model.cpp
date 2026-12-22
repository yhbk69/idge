/**
 * @file frmmain_settings_model.cpp
 * @brief 任务模型表与模型库的管理、导入和测试。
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

// ============================================================
// touchComboQss: 表格内下拉的**本体**样式（弹层行高不在这里，见 theme::makeComboTouch）
//   padding 上下取 6：T2 的总高是 42 + 2*6 + 2*1 = 56，写成 4 就只有 52，
//   同一张表里下拉比旁边的按钮矮 4px，看着像"没跟上档"。
//   QString::arg 每次替换当前编号最低的占位符的全部出现。
// ============================================================
static QString touchComboQss()
{
    return QStringLiteral(
        "QComboBox { background: %1; color: %2; border: 1px solid %3; border-radius: 4px;"
        "  min-height: %4px; padding: 6px 8px; font-size: %5px; }"
        "QComboBox::drop-down { width: 28px; }")
        .arg(theme::color(theme::FIELD), theme::color(theme::TEXT), theme::color(theme::BORDER))
        .arg(theme::TOUCH_FIELD_MIN_H)
        .arg(theme::FS_BODY);
}

// ============================================================
// initTaskConfigUi: "任务模型"分组框（一行一个任务）
//   每个任务单独绑定模型 + 报警类别（普通检测任务）+ 置信度（该模型覆盖）。
//   报警类别只对 安全着装/吸烟/明火 三个检测任务可配；登高/动火看护是规则任务，
//   不产普通检测报警，该列显示"—"。
// ============================================================
void frmMain::initTaskConfigUi()
{
    QVBoxLayout *contentLayout = settingsTabLayout(kTabModels);
    if (!contentLayout) {
        qWarning() << "initTaskConfigUi: 模型页布局未找到，任务模型表未加入";
        return;
    }

    QGroupBox *group = new QGroupBox(QStringLiteral("任务模型"));
    group->setStyleSheet(theme::panel(theme::PANEL));
    QVBoxLayout *v = new QVBoxLayout(group);

    taskConfigTable_ = new QTableWidget(0, 4);
    taskConfigTable_->setHorizontalHeaderLabels(
        {QStringLiteral("任务"), QStringLiteral("模型"), QStringLiteral("报警类别"),
         QStringLiteral("置信度")});
    taskConfigTable_->verticalHeader()->setVisible(false);
    taskConfigTable_->verticalHeader()->setDefaultSectionSize(theme::TOUCH_TABLE_ROW);
    taskConfigTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    taskConfigTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    taskConfigTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    taskConfigTable_->setShowGrid(false);
    taskConfigTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    taskConfigTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    taskConfigTable_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    taskConfigTable_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    taskConfigTable_->setMinimumHeight(kTableHeaderH + kModelTableMinRows * theme::TOUCH_TABLE_ROW);
    taskConfigTable_->setMaximumHeight(kTableHeaderH + kModelTableMaxRows * theme::TOUCH_TABLE_ROW);
    taskConfigTable_->setStyleSheet(QString(
        "QTableWidget { background: %1; border: 1px solid %2; color: %3; font-size: %4px; }"
        "QTableWidget::item { padding: 4px 8px; border-bottom: 1px solid %2; }"
        "QTableWidget::item:selected { background: %5; }"
        "QHeaderView::section { background: %2; color: %3; padding: 4px 8px; border: none; }")
        .arg(theme::color(theme::FIELD), theme::color(theme::BORDER), theme::color(theme::TEXT))
        .arg(theme::FS_BODY)
        .arg(theme::color(theme::HOVER)));
    v->addWidget(taskConfigTable_);

    contentLayout->insertWidget(contentLayout->count() - 1, group);
    refreshTaskConfigTable();
}

// 模型任务名中文优先：界面显示"中文（英文 task）"，配置与 labels.txt 仍用英文
static QString modelTaskDisplayLabel(const QString &task)
{
    if (task.isEmpty())
        return QStringLiteral("—");
    static const QHash<QString, QString> kTaskLabels = {
        {QStringLiteral("detect"), QStringLiteral("目标检测")},
        {QStringLiteral("detection"), QStringLiteral("目标检测")},
        {QStringLiteral("seg"), QStringLiteral("图像分割")},
        {QStringLiteral("segmentation"), QStringLiteral("图像分割")},
        {QStringLiteral("ocr"), QStringLiteral("文字识别")},
        {QStringLiteral("face"), QStringLiteral("人脸识别")},
        {QStringLiteral("behavior"), QStringLiteral("行为识别")},
        {QStringLiteral("ppe"), QStringLiteral("防护装备识别")},
        {QStringLiteral("fire"), QStringLiteral("明火识别")},
        {QStringLiteral("smoke"), QStringLiteral("烟雾识别")},
        {QStringLiteral("ladder"), QStringLiteral("登高识别")},
        {QStringLiteral("cigarette"), QStringLiteral("吸烟识别")},
        {QStringLiteral("tools"), QStringLiteral("工器具识别")},
    };
    const QString zh = kTaskLabels.value(task.toLower());
    return zh.isEmpty() ? task : QStringLiteral("%1 %2").arg(zh, task);
}

// 报警类别中文优先：显示"中文（英文类名）"，存储/匹配仍用英文类名
static QString alarmClassDisplayLabel(const QString &cls)
{
    const QString zh = alarm_labels::classNameZh(cls);
    return zh == cls ? cls : QStringLiteral("%1 %2").arg(zh, cls);
}

// 表格行内的类别按钮空间小，只显示中文；完整"中文（英文）"放 tooltip
static QString alarmClassZhLabel(const QString &cls)
{
    return alarm_labels::classNameZh(cls);
}

static QStringList alarmClassDisplayList(const QStringList &classes)
{
    QStringList display;
    display.reserve(classes.size());
    for (const QString &cls : classes)
        display << alarmClassDisplayLabel(cls);
    return display;
}

// 报警类别按钮文字：全部类名行内列出。
static QString alarmClassesButtonText(const QStringList &classes)
{
    if (classes.isEmpty())
        return QStringLiteral("不报警");
    QStringList display;
    display.reserve(classes.size());
    for (const QString &cls : classes)
        display << alarmClassZhLabel(cls);
    return display.join(QStringLiteral("、"));
}


// ============================================================
// refreshTaskConfigTable: 重建任务模型表（5 个任务）
//   每个任务一行：任务 / 模型 / 报警类别 / 置信度。报警类别只对检测任务可配。
// ⚠ 首句 reg.rescan() 在 GUI 线程逐模型 sha256；改置信度/报警类别只 apply 不 refresh。
// ============================================================
void frmMain::refreshTaskConfigTable()
{
    if (!taskConfigTable_)
        return;
    ConfigManager &cfg = ConfigManager::instance();
    ModelRegistry &reg = ModelRegistry::instance();
    reg.rescan();
    const QStringList libIds = reg.ids();

    taskConfigTable_->clearSpans();
    taskConfigTable_->setRowCount(0);
    QStringList tasks=ConfigManager::builtinTaskIds();
    tasks<<"fence_person"<<"fence_depth"<<"count_face_detect"<<"count_face_match"<<"count_tools";
    taskConfigTable_->setFixedHeight(kTableHeaderH+tasks.size()*theme::TOUCH_TABLE_ROW+4);
    for (const QString &task : tasks) {
        const bool count=task.startsWith("count_");
        const bool face=task.startsWith("count_face_");
        const int r = taskConfigTable_->rowCount();
        taskConfigTable_->insertRow(r);
        const QString modelId = cfg.taskModel(task);

        // --- 列 0：任务名 ---
        QTableWidgetItem *nameItem = new QTableWidgetItem(ConfigManager::taskDisplayName(task));
        nameItem->setFlags(nameItem->flags() & ~Qt::ItemIsEditable);
        taskConfigTable_->setItem(r, 0, nameItem);

        // --- 列 1：模型（库内下拉；改模型 = 槽位形状可能变，整路重开） ---
        QComboBox *modelCombo = new QComboBox;
        modelCombo->setStyleSheet(touchComboQss());
        theme::makeComboTouch(modelCombo);
        for (const QString &id:libIds) {
            const bool labelled=!reg.meta(id).classes.isEmpty();
            // Face exports have no detector class list. YOLO models require labels.
            if (task=="fence_depth") {
                if (reg.meta(id).task!="depth") continue;
            } else if (task=="fence_person") {
                if (!reg.meta(id).classes.contains(geofence::FenceManager::instance().alarmClass())) continue;
            } else if (reg.meta(id).task=="depth" || (id!=modelId && (face ? labelled : !labelled))) continue;
            const auto name=reg.displayName(id);
            modelCombo->addItem(name.isEmpty() || name==id?id:name+" · "+id,id);
        }
        if (!libIds.contains(modelId))
            modelCombo->addItem(modelId.isEmpty()?tr("未绑定"):modelId+tr("（缺失）"),modelId);
        modelCombo->setCurrentIndex(modelCombo->findData(modelId));
        connect(modelCombo, QOverload<int>::of(&QComboBox::activated), this,
                [this, task, modelCombo](int) {
                    const QString next = modelCombo->currentData().toString();
                    ConfigManager &c = ConfigManager::instance();
                    if (c.taskModel(task) == next)
                        return;
                    if (task.startsWith("count_")) {
                        if (!applyCountBinding(task,next)) {
                            modelCombo->setCurrentIndex(modelCombo->findData(c.taskModel(task)));
                            QMessageBox::warning(this,tr("清点模型"),tr("模型加载失败或正在清点"));
                            return;
                        }
                        c.setTaskModel(task,next);
                        c.save();
                        refreshModelLibraryTable();
                        return;
                    }
                    c.setTaskModel(task, next);
                    c.save();
                    log("system", QStringLiteral("任务 %1 模型: %2")
                                      .arg(ConfigManager::taskDisplayName(task), next));
                    // 模型变了 → 槽位集合可能增删；重扫表 + 重开用到该任务的通道
                    refreshTaskConfigTable();
                    refreshModelLibraryTable();
                    if (task.startsWith("fence_")) {
                        for (int ch=0;ch<c.channelCount();++ch) applyChannelConfigNow(ch);
                        return;
                    }
                    for (int ch : channelsUsingTask(task))
                        applyChannelConfigNow(ch);
                });
        taskConfigTable_->setCellWidget(r, 1, modelCombo);

        if (count || task.startsWith("fence_")) {
            taskConfigTable_->setSpan(r,1,1,3);
            continue;
        }
        // --- 列 2：报警类别（检测任务可配，看护任务显示"—"） ---
        if (ConfigManager::taskHasAlarmClass(task)) {
            QPushButton *clsBtn = new QPushButton;
            clsBtn->setStyleSheet(theme::miniButton(theme::BTN_SECONDARY));   // 行内 T3 档
            clsBtn->setText(alarmClassesButtonText(cfg.taskAlarmClasses(task)));
            connect(clsBtn, &QPushButton::clicked, this,
                    [this, task, clsBtn]() { openTaskAlarmClassesDialog(task, clsBtn); });
            taskConfigTable_->setCellWidget(r, 2, clsBtn);
        } else {
            QTableWidgetItem *ruleItem = new QTableWidgetItem(QStringLiteral("规则任务"));
            ruleItem->setFlags(ruleItem->flags() & ~Qt::ItemIsEditable);
            taskConfigTable_->setItem(r, 2, ruleItem);
        }

        // --- 列 3：置信度（该任务绑定模型的每模型覆盖） ---
        QComboBox *confCombo = new QComboBox;
        confCombo->setStyleSheet(touchComboQss());
        theme::makeComboTouch(confCombo);
        confCombo->addItem(QStringLiteral("跟随全局 %1")
                               .arg(cfg.confThreshold(), 0, 'f', 2), kConfFollowGlobal);
        for (int step = 1; step <= 19; ++step)
            confCombo->addItem(QString::number(step / 20.0, 'f', 2), step);
        const float storedConf = cfg.modelConfThreshold(modelId);
        int confIdx = 0;
        if (storedConf >= 0.f) {
            const int step = qRound(storedConf * 20.f);
            confIdx = confCombo->findData(step);
            if (confIdx < 0 || qAbs(step / 20.0 - static_cast<double>(storedConf)) > 1e-3) {
                confCombo->addItem(QStringLiteral("自定义 %1")
                                   .arg(QString::number(storedConf, 'f', 3)), kConfCustom);
                confIdx = confCombo->count() - 1;
            }
        }
        confCombo->setCurrentIndex(confIdx);
        connect(confCombo, QOverload<int>::of(&QComboBox::activated), this,
                [this, modelId, confCombo](int) {
                    const int item = confCombo->currentData().toInt();
                    if (item == kConfCustom)
                        return;
                    ConfigManager &c = ConfigManager::instance();
                    if (item == kConfFollowGlobal)
                        c.clearModelConfThreshold(modelId);
                    else
                        c.setModelConfThreshold(modelId, item / 20.0);
                    c.save();
                    log("system", QStringLiteral("模型 %1 置信度: %2，生效 %3")
                            .arg(modelId,
                                 item == kConfFollowGlobal
                                     ? QStringLiteral("跟随全局")
                                     : QString::number(item / 20.0, 'f', 2))
                            .arg(ModelRegistry::resolveConfThreshold(modelId), 0, 'f', 3));
                    applyModelParamsNow(modelId);
                });
        taskConfigTable_->setCellWidget(r, 3, confCombo);
    }
}

// ============================================================
// channelsUsingTask: 哪些通道的流开启了该任务
// ============================================================
QList<int> frmMain::channelsUsingTask(const QString &taskId) const
{
    ConfigManager &cfg = ConfigManager::instance();
    QList<int> chs;
    for (int ch = 0; ch < cfg.channelCount(); ++ch) {
        const QString sid = cfg.channelSourceId(ch);
        if (sid.isEmpty())
            continue;
        if (cfg.streamFeatures(sid).contains(taskId))
            chs << ch;
    }
    return chs;
}

// ============================================================
// applyTaskConfigNow: 任务报警类别改动即时生效（推给开启该任务的通道）
// ============================================================
void frmMain::applyTaskConfigNow(const QString &taskId)
{
    QStringList live;
    for (int ch : channelsUsingTask(taskId)) {
        if (pushSlotParamsToChannel(ch))
            live << QString::number(ch + 1);
    }
    if (!live.isEmpty())
        log("system", QStringLiteral("任务 %1 报警类别已即时生效: 通道%2")
                          .arg(ConfigManager::taskDisplayName(taskId), live.join(QStringLiteral("、"))));
}

// ============================================================
// openTaskAlarmClassesDialog: 勾选某任务的报警类别（多选，仅检测任务）
// ============================================================
void frmMain::openTaskAlarmClassesDialog(const QString &taskId, QPushButton *btn)
{
    ConfigManager &cfg = ConfigManager::instance();
    ModelRegistry &reg = ModelRegistry::instance();
    const QString libId = cfg.taskModel(taskId);
    const QStringList current = cfg.taskAlarmClasses(taskId);
    const QStringList labels = reg.contains(libId) ? reg.meta(libId).classes : QStringList{};

    QStringList ordered = labels;
    for (const QString &c : current)
        if (!ordered.contains(c))
            ordered << c;

    QDialog dlg(this);
    dlg.setWindowTitle(QStringLiteral("%1 报警类别").arg(ConfigManager::taskDisplayName(taskId)));
    dlg.resize(760, 640);
    QVBoxLayout *v = new QVBoxLayout(&dlg);

    QListWidget *list = new QListWidget;
    list->setStyleSheet(theme::field(theme::PANEL));
    const QColor checkedFg = QColor(theme::color(theme::TEXT));
    const QColor normalFg = QColor(theme::color(theme::TEXT_MUTED));
    auto applyChecked = [checkedFg, normalFg](QListWidgetItem *row) {
        const bool on = row->checkState() == Qt::Checked;
        row->setForeground(on ? checkedFg : normalFg);
        QFont f = row->font();
        f.setBold(on);
        row->setFont(f);
    };
    if (ordered.isEmpty()) {
        QListWidgetItem *item = new QListWidgetItem(list);
        item->setText(QStringLiteral("该模型不在库中或无类名，无法选择"));
        item->setForeground(normalFg);
        item->setFlags(item->flags() & ~Qt::ItemIsEnabled & ~Qt::ItemIsSelectable);
        item->setSizeHint(QSize(0, 72));
    }
    for (const QString &c : ordered) {
        const bool stale = !labels.contains(c);
        QListWidgetItem *item = new QListWidgetItem(list);
        item->setText(stale ? QStringLiteral("%1  标签外类别").arg(alarmClassDisplayLabel(c))
                            : alarmClassDisplayLabel(c));
        item->setData(Qt::UserRole, c);
        item->setSizeHint(QSize(0, 72));
        item->setFlags(item->flags() & ~Qt::ItemIsUserCheckable);
        item->setCheckState(current.contains(c) ? Qt::Checked : Qt::Unchecked);
        applyChecked(item);
    }
    v->addWidget(list);

    auto pickedClasses = [list]() {
        QStringList picked;
        for (int i = 0; i < list->count(); ++i) {
            QListWidgetItem *item = list->item(i);
            if (item->checkState() == Qt::Checked)
                picked << item->data(Qt::UserRole).toString();
        }
        return picked;
    };
    connect(list, &QListWidget::itemClicked, this,
            [applyChecked](QListWidgetItem *item) {
                if (!item || !(item->flags() & Qt::ItemIsEnabled))
                    return;
                item->setCheckState(item->checkState() == Qt::Checked ? Qt::Unchecked : Qt::Checked);
                applyChecked(item);
            });

    QHBoxLayout *tools = new QHBoxLayout;
    QPushButton *allBtn = new QPushButton(QStringLiteral("全选"));
    QPushButton *noneBtn = new QPushButton(QStringLiteral("清空"));
    for (QPushButton *b : {allBtn, noneBtn}) {
        b->setMinimumSize(140, 72);
        b->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
    }
    auto setAll = [list, applyChecked](Qt::CheckState st) {
        for (int i = 0; i < list->count(); ++i) {
            QListWidgetItem *item = list->item(i);
            if (!(item->flags() & Qt::ItemIsEnabled))
                continue;
            item->setCheckState(st);
            applyChecked(item);
        }
    };
    connect(allBtn, &QPushButton::clicked, this, [setAll]() { setAll(Qt::Checked); });
    connect(noneBtn, &QPushButton::clicked, this, [setAll]() { setAll(Qt::Unchecked); });
    tools->addWidget(allBtn);
    tools->addWidget(noneBtn);
    tools->addStretch();
    v->addLayout(tools);

    QtHelper::enableTouchScroll(list);

    QDialogButtonBox *box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    box->button(QDialogButtonBox::Ok)->setText(QStringLiteral("确定"));
    box->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
    connect(box, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(box, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    v->addWidget(box);

    if (dlg.exec() != QDialog::Accepted)
        return;

    const QStringList picked = pickedClasses();
    cfg.setTaskAlarmClasses(taskId, picked);
    cfg.save();
    log("system", QStringLiteral("任务 %1 报警类别: %2")
                      .arg(ConfigManager::taskDisplayName(taskId),
                           picked.isEmpty() ? QStringLiteral("不报警")
                                            : alarmClassDisplayList(picked).join(QStringLiteral("、"))));
    applyTaskConfigNow(taskId);
    if (btn)
        btn->setText(alarmClassesButtonText(picked));
}

// ============================================================
// initGeofenceUi: 围栏配置区（独立于级联模型）
//   围栏不属于 ppe 这些级联槽位：它复用本通道已有的检测结果，只做几何
//   判定，所以类别是**单值**（默认 person），另加一个报警最小间隔（进入沿才是主判据）。
// ============================================================

void frmMain::initModelLibraryUi()
{
    QVBoxLayout *contentLayout = settingsTabLayout(kTabModels);
    if (!contentLayout) {
        qWarning() << "initModelLibraryUi: 模型页布局未找到，模型库管理区未加入";
        return;
    }

    QGroupBox *group = new QGroupBox("模型库管理");
    group->setStyleSheet(theme::panel(theme::PANEL));
    QVBoxLayout *v = new QVBoxLayout(group);

    QHBoxLayout *bar = new QHBoxLayout();
    QPushButton *btnRefresh = new QPushButton("刷新");
    QPushButton *btnImport = new QPushButton("导入模型...");
    QPushButton *btnZip = new QPushButton("导入zip包...");
    QPushButton *btnTest = new QPushButton("测试选中");
    QPushButton *btnUpdate = new QPushButton("更新选中模型...");
    QPushButton *btnRollback = new QPushButton("版本/回滚...");
    QPushButton *btnDelete = new QPushButton("删除选中");
    btnRefresh->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
    btnImport->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
    btnZip->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
    btnTest->setStyleSheet(theme::mainButton(theme::SUCCESS));
    btnUpdate->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
    btnRollback->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
    btnDelete->setStyleSheet(theme::mainButton(theme::DANGER));
    bar->addWidget(btnRefresh);
    bar->addWidget(btnImport);
    bar->addWidget(btnZip);
    bar->addWidget(btnTest);
    bar->addWidget(btnUpdate);
    bar->addWidget(btnRollback);
    bar->addWidget(btnDelete);
    bar->addStretch();
    v->addLayout(bar);

    modelLibTable_ = new QTableWidget(0, 7);
    modelLibTable_->setHorizontalHeaderLabels(
        {QStringLiteral("模型标识"), QStringLiteral("名称"), QStringLiteral("任务"),
         QStringLiteral("类别数"), QStringLiteral("输入"), QStringLiteral("关联功能 / 视频流"),
         QStringLiteral("版本/历史")});
    modelLibTable_->verticalHeader()->setVisible(false);
    modelLibTable_->verticalHeader()->setDefaultSectionSize(theme::TOUCH_TABLE_ROW);
    modelLibTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    modelLibTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    modelLibTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    modelLibTable_->setShowGrid(false);
    modelLibTable_->horizontalHeader()->setStretchLastSection(false);
    modelLibTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    // 行高 56 后按"表头 48 + N 行"重算上下限，否则可见行数会被行长挤没
    modelLibTable_->setMinimumHeight(kTableHeaderH + kModelTableMinRows * theme::TOUCH_TABLE_ROW);
    modelLibTable_->setMaximumHeight(kTableHeaderH + kModelTableMaxRows * theme::TOUCH_TABLE_ROW);
    modelLibTable_->setStyleSheet(QString(
        "QTableWidget { background: %1; border: 1px solid %2; color: %3; font-size: %4px; }"
        "QTableWidget::item { padding: 4px 8px; border-bottom: 1px solid %2; }"
        "QTableWidget::item:selected { background: %5; }"
        "QHeaderView::section { background: %2; color: %3; padding: 4px 8px; border: none; }")
        .arg(theme::color(theme::FIELD), theme::color(theme::BORDER), theme::color(theme::TEXT))
        .arg(theme::FS_BODY)
        .arg(theme::color(theme::HOVER)));
    v->addWidget(modelLibTable_);

    connect(btnRefresh, &QPushButton::clicked, this, [this]() {
        refreshModelLibraryTable();
        refreshTaskConfigTable();
        reloadEquipmentService();   // 手工刷库也可能对应外部已拷入的模型目录
    });
    connect(btnImport, &QPushButton::clicked, this, &frmMain::importModelViaDialog);
    connect(btnZip, &QPushButton::clicked, this, &frmMain::importModelZip);
    connect(btnTest, &QPushButton::clicked, this, &frmMain::testSelectedModel);
    connect(btnUpdate, &QPushButton::clicked, this, &frmMain::updateSelectedModel);
    connect(btnRollback, &QPushButton::clicked, this, &frmMain::rollbackSelectedModel);
    connect(btnDelete, &QPushButton::clicked, this, &frmMain::deleteSelectedModel);

    contentLayout->insertWidget(contentLayout->count() - 1, group);
    refreshModelLibraryTable();
}

// ============================================================
// refreshModelLibraryTable: rescan 库并重建表格
// ============================================================
void frmMain::refreshModelLibraryTable()
{
    if (!modelLibTable_) return;
    ConfigManager &cfg = ConfigManager::instance();
    ModelRegistry &reg = ModelRegistry::instance();
    reg.rescan();
    modelLibTable_->setRowCount(0);
    int row = 0;
    const QStringList ids = reg.ids();
    for (const QString &id : ids) {
        const ModelMeta m = reg.meta(id);
        modelLibTable_->insertRow(row);
        const QStringList streamIds = stream_model::streamIds(cfg, id);
        auto usage=stream_model::joinLabels(cfg,streamIds);
        for (const auto &task:{"count_face_detect","count_face_match","count_tools"})
            if (cfg.taskModel(task)==id) usage=ConfigManager::taskDisplayName(task)+(streamIds.isEmpty()?QString():" · "+usage);
        const QStringList cols = {
            m.id,
            m.displayName,
            modelTaskDisplayLabel(m.task),
            QString::number(m.numClasses),
            QString("%1x%2").arg(m.inputWidth).arg(m.inputHeight),
            usage,
            // 版本号 + 已归档的历史条数。括号里是 0 表示这份权重是"第一代"，
            // 还没被更新过；不是 0 就能点「版本/回滚」挑回去。
            QStringLiteral("%1 · 历史 %2").arg(m.version.isEmpty() ? QStringLiteral("—")
                                                                       : m.version)
                                           .arg(reg.archivedVersions(id).size()),
        };
        for (int c = 0; c < cols.size(); ++c)
            modelLibTable_->setItem(row, c, new QTableWidgetItem(cols[c]));
        ++row;
    }
}

// ============================================================
// importModelViaDialog: 三步导入（rknn → labels(可跳过) → id）
//   importModel 内置 sha256 去重；成功后同步刷新表格与下拉
// ============================================================
void frmMain::importModelViaDialog()
{
    QString rknn = QFileDialog::getOpenFileName(
        this, "导入模型 (1/3): 选择 .rknn 文件", "model", "RKNN 模型 (*.rknn)");
    if (rknn.isEmpty()) return;

    QString labels = QFileDialog::getOpenFileName(
        this, "导入模型 (2/3): 选择标签文件（可取消=跳过）", "model",
        "文本文件 (*.txt);;所有文件 (*)");

    bool ok = false;
    QString id = QInputDialog::getText(
        this, "导入模型 (3/3): 指定 id",
        "库内目录名（小写字母/数字/-/_）:",
        QLineEdit::Normal, QFileInfo(rknn).completeBaseName().toLower(), &ok)
                     .trimmed();
    if (!ok || id.isEmpty()) return;

    QString err;
    if (ModelRegistry::instance().importModel(rknn, labels, id, err)) {
        refreshModelLibraryTable();
        refreshTaskConfigTable();
        reloadEquipmentService();
        QMessageBox::information(this, "导入成功",
            err.isEmpty() ? QString("已导入模型: %1").arg(id) : err);
        log("model", QString("模型库导入: %1").arg(err.isEmpty() ? id : err));
    } else {
        QMessageBox::warning(this, "导入失败", err);
        log("model", QString("模型库导入失败: %1").arg(err));
    }
}

// ============================================================
// importModelZip: zip 模型包一键导入（换库/分发场景）
//   布局约定：包内每个模型一个目录，含 model.rknn（labels.txt 可选）；
//   容忍 zip 自带的顶层文件夹（向下多探一层）。
//   流程：解压临时目录 → 收集模型目录 → 逐个 importModel（sha256 去重）
//        → 清理临时目录 → 刷新表格/下拉
// ============================================================
void frmMain::importModelZip()
{
    const QString zip = QFileDialog::getOpenFileName(
        this, "导入 zip 模型包", "model", "Zip 模型包 (*.zip)");
    if (zip.isEmpty()) return;

    const QString tmp = QDir::temp().filePath(
        QStringLiteral("idge_model_zip_%1").arg(QDateTime::currentMSecsSinceEpoch()));
    if (!QDir().mkpath(tmp)) {
        QMessageBox::warning(this, "解压失败", "无法创建临时目录: " + tmp);
        return;
    }
    const int rc = QProcess::execute("unzip", {"-q", "-o", zip, "-d", tmp});
    if (rc != 0) {
        QDir(tmp).removeRecursively();
        QMessageBox::warning(this, "解压失败",
            QString("unzip 退出码 %1（zip 损坏或解压工具缺失）").arg(rc));
        return;
    }

    // 收集含 model.rknn 的目录：根 → 一级子目录 → 二级子目录
    QStringList modelDirs;
    QDir t(tmp);
    if (t.exists("model.rknn")) {
        modelDirs << t.absolutePath();
    } else {
        const QFileInfoList l1 = t.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QFileInfo &d1 : l1) {
            QDir q1(d1.absoluteFilePath());
            if (q1.exists("model.rknn")) {
                modelDirs << q1.absolutePath();
                continue;
            }
            const QFileInfoList l2 = q1.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
            for (const QFileInfo &d2 : l2) {
                QDir q2(d2.absoluteFilePath());
                if (q2.exists("model.rknn"))
                    modelDirs << q2.absolutePath();
            }
        }
    }
    if (modelDirs.isEmpty()) {
        QDir(tmp).removeRecursively();
        QMessageBox::warning(this, "未找到模型",
            "zip 内未找到含 model.rknn 的模型目录");
        return;
    }

    QStringList okList, dupList, failList;
    for (const QString &dirPath : modelDirs) {
        QString id = QFileInfo(dirPath).fileName().toLower();
        id.replace(' ', '-');
        const QString srcLabel = QFile::exists(dirPath + "/labels.txt")
            ? dirPath + "/labels.txt" : QString();
        QString err;
        if (ModelRegistry::instance().importModel(dirPath + "/model.rknn", srcLabel, id, err)) {
            (err.isEmpty() ? okList : dupList) << (err.isEmpty() ? id : err);
        } else {
            failList << QString("%1: %2").arg(id, err);
        }
    }
    QDir(tmp).removeRecursively();
    refreshModelLibraryTable();
    refreshTaskConfigTable();
    reloadEquipmentService();

    QString summary = QString("共 %1 个模型目录\n新导入: %2\n跳过(重复): %3")
        .arg(modelDirs.size())
        .arg(okList.isEmpty() ? "无" : okList.join(", "))
        .arg(dupList.isEmpty() ? "无" : QStringList(dupList).join("; "));
    if (!failList.isEmpty())
        summary += "\n失败:\n" + failList.join("\n");
    QMessageBox::information(this, "zip 导入结果", summary);
    log("model", QString("zip 模型包导入: 成功 %1, 重复 %2, 失败 %3")
            .arg(okList.size()).arg(dupList.size()).arg(failList.size()));
}

// ============================================================
// deleteSelectedModel: 删除表格选中模型（registry 内做引用检查）
//   registry.deleteModel 移入 model/.trash/，非物理删除
// ============================================================
void frmMain::deleteSelectedModel()
{
    if (!modelLibTable_) return;
    const int row = modelLibTable_->currentRow();
    if (row < 0 || !modelLibTable_->item(row, 0)) {
        QMessageBox::information(this, "删除模型", "请先在列表中选中一行模型");
        return;
    }
    const QString id = modelLibTable_->item(row, 0)->text();
    if (QtHelper::askConfirm(this, QStringLiteral("删除模型"),
                             QStringLiteral("确认把模型 [%1] 移出模型库？\n目录将移入 model/.trash/，可人工恢复。")
                                 .arg(id))
        != QMessageBox::Ok) {
        return;
    }

    QString err;
    if (ModelRegistry::instance().deleteModel(id, err)) {
        refreshModelLibraryTable();
        refreshTaskConfigTable();
        reloadEquipmentService();
        log("model", QString("模型库移除: %1").arg(id));
    } else {
        QMessageBox::warning(this, "删除被拒", err);
    }
}

// ============================================================
// updateSelectedModel: 更换同一 id 的权重，原权重归档保留
// ============================================================
// 现场迭代模型时 id 不变（通道的模型列表、参数表都按 id 引用），更新的是那份 .rknn。
// 原权重归档在 data/model_versions/<id>/<版本号>/，可回滚。
void frmMain::updateSelectedModel()
{
    if (!modelLibTable_) return;
    const int row = modelLibTable_->currentRow();
    if (row < 0 || !modelLibTable_->item(row, 0)) {
        QMessageBox::information(this, "更新模型", "请先在列表中选中一行模型");
        return;
    }
    const QString id = modelLibTable_->item(row, 0)->text();
    ModelRegistry &reg = ModelRegistry::instance();
    const ModelMeta m = reg.meta(id);
    if (m.id.isEmpty()) {
        QMessageBox::warning(this, "更新模型", "模型不在库中: " + id);
        return;
    }

    QString rknn = QFileDialog::getOpenFileName(
        this, QStringLiteral("更新模型 [%1]: 选择新的 .rknn 文件").arg(id),
        "model", "RKNN 模型 (*.rknn)");
    if (rknn.isEmpty()) return;

    const QString labels = QFileDialog::getOpenFileName(
        this, QStringLiteral("更新模型 %1：选择标签文件，可取消沿用原标签").arg(id),
        "model", "文本文件 (*.txt);;所有文件 (*)");

    const int users = reg.referenceCount(id);
    if (QtHelper::askConfirm(
            this, QStringLiteral("更新模型"),
            QStringLiteral("确认用新权重替换 [%1]？\n"
                           "现役那份（版本 %2）会归档到 data/model_versions/%1/，可回滚。\n"
                           "本模型被 %3 个通道引用，替换后这些通道会重新拉流。")
                .arg(id)
                .arg(m.version.isEmpty() ? QStringLiteral("—") : m.version)
                .arg(users))
        != QMessageBox::Ok) {
        return;
    }

    QString err;
    if (!reg.updateModel(id, rknn, labels, err)) {
        QMessageBox::warning(this, "更新失败", err);
        log("model", QStringLiteral("模型库更新失败: %1 %2").arg(id, err));
        return;
    }
    // 权重更换后需重建 NPU 上下文，因此按引用通道重开流。
    const QList<int> channels = ConfigManager::instance().modelParamUsers(id);
    for (int ch : channels)
        applyChannelConfigNow(ch);
    refreshModelLibraryTable();
    refreshTaskConfigTable();
    for (const QString &task:QStringList{"count_face_detect","count_face_match","count_tools"}) {
        if (ConfigManager::instance().taskModel(task)==id && !applyCountBinding(task,id)) {
            QMessageBox::warning(this,tr("清点模型"),tr("库版本已更改，%1 加载失败").arg(ConfigManager::taskDisplayName(task)));
            return;
        }
    }
    QMessageBox::information(this, "更新模型",
                             err.isEmpty()
                                 ? QStringLiteral("已更新 [%1]，引用通道 %2 路已重开").arg(id)
                                       .arg(channels.size())
                                 : err);
    log("model", QStringLiteral("模型库更新: %1 %2").arg(id, err));
}

// ============================================================
// rollbackSelectedModel: 从归档版本里挑一份放回库里
// ============================================================
void frmMain::rollbackSelectedModel()
{
    if (!modelLibTable_) return;
    const int row = modelLibTable_->currentRow();
    if (row < 0 || !modelLibTable_->item(row, 0)) {
        QMessageBox::information(this, "版本回滚", "请先在列表中选中一行模型");
        return;
    }
    const QString id = modelLibTable_->item(row, 0)->text();
    ModelRegistry &reg = ModelRegistry::instance();
    const QStringList versions = reg.archivedVersions(id);
    if (versions.isEmpty()) {
        QMessageBox::information(
            this, "版本回滚",
            QStringLiteral("[%1] 还没有历史版本。\n换过一次权重之后，这里就能选回到上一版。").arg(id));
        return;
    }
    const QString current = reg.meta(id).version;

    bool ok = false;
    // 列表第一项为当前版本占位项，选择它不产生改动
    QStringList items;
    items << QStringLiteral("当前版本 %1，不改动").arg(current.isEmpty() ? QStringLiteral("—") : current);
    items << versions;
    const QString picked = QInputDialog::getItem(
        this, QStringLiteral("版本回滚 [%1]").arg(id),
        QStringLiteral("归档在 data/model_versions/%1/ 的历史版本，新到旧:").arg(id),
        items, 1, false, &ok);
    if (!ok || picked.isEmpty() || picked == items.first())
        return;
    const QString version = picked;

    if (QtHelper::askConfirm(
            this, QStringLiteral("版本回滚"),
            QStringLiteral("确认把 [%1] 回滚到版本 %2？\n"
                           "现役那份（版本 %3）也会先归档，滚错了还能再滚回来。")
                .arg(id, version, current.isEmpty() ? QStringLiteral("—") : current))
        != QMessageBox::Ok) {
        return;
    }

    QString err;
    if (!reg.rollbackModel(id, version, err)) {
        QMessageBox::warning(this, "回滚失败", err);
        log("model", QStringLiteral("模型回滚失败: %1 %2 %3").arg(id, version, err));
        return;
    }
    const QList<int> channels = ConfigManager::instance().modelParamUsers(id);
    for (int ch : channels)
        applyChannelConfigNow(ch);
    refreshModelLibraryTable();
    refreshTaskConfigTable();
    for (const QString &task:QStringList{"count_face_detect","count_face_match","count_tools"}) {
        if (ConfigManager::instance().taskModel(task)==id && !applyCountBinding(task,id)) {
            QMessageBox::warning(this,tr("清点模型"),tr("库版本已更改，%1 加载失败").arg(ConfigManager::taskDisplayName(task)));
            return;
        }
    }
    QMessageBox::information(this, "版本回滚",
                             QStringLiteral("已把 [%1] 回滚到 %2，引用通道 %3 路已重开")
                                 .arg(id, version)
                                 .arg(channels.size()));
    log("model", QStringLiteral("模型回滚: %1 -> %2").arg(id, version));
}

// ============================================================
// testSelectedModel: 对选中模型做单帧推理验证（P2 验证工具）
//   现场构造 YOLO11Model（NPU 加载约数秒，期间 GUI 短暂阻塞，
//   验证工具可接受）→ detect(assets/test/test.jpg) → 报检出数与明细；
//   函数退出即析构，release_yolo11_model 归还 NPU 资源
// ============================================================
void frmMain::testSelectedModel()
{
    if (!modelLibTable_) return;
    const int row = modelLibTable_->currentRow();
    if (row < 0 || !modelLibTable_->item(row, 0)) {
        QMessageBox::information(this, "模型测试", "请先在列表中选中一行模型");
        return;
    }
    const QString id = modelLibTable_->item(row, 0)->text();
    ModelRegistry &reg = ModelRegistry::instance();
    const ModelMeta m = reg.meta(id);
    if (m.id.isEmpty()) {
        QMessageBox::warning(this, "模型测试", "模型不在库中: " + id);
        return;
    }
    const QString testImage = RuntimePaths::assetsTestImage();
    if (!QFileInfo::exists(testImage)) {
        QMessageBox::warning(this, "模型测试", "测试图片不存在: " + testImage);
        return;
    }

    QApplication::setOverrideCursor(Qt::WaitCursor);
    QString summary;
    int detCount = 0;
    try {
        YOLO11Model model(reg.modelPath(id).toStdString(),
                          reg.labelPath(id).toStdString(),
                          RKNN_NPU_CORE_AUTO,
                          // 兜底传 0：构造函数会按标签行数取，再按模型输出通道夹取。
                          // 写死 80 会让非 COCO 模型（如 1 类 cigarette）越界读 NPU 缓冲。
                          m.numClasses > 0 ? m.numClasses : 0);

        image_buffer_t img{};
        const int rc = read_image(testImage.toUtf8().constData(), &img);
        if (rc != 0 || img.virt_addr == NULL) {
            QApplication::restoreOverrideCursor();
            QMessageBox::warning(this, "模型测试", "测试图片解码失败: " + testImage);
            return;
        }

        object_detect_result_list results;
        // 阈值按该库 id 走同一条回落链：这里若还用 detect() 的形参默认值，
        // 现场就会看到"测试页框一堆、监控页一个不见"，然后怀疑设置没生效。
        const float testConf = ModelRegistry::resolveConfThreshold(id);
        const float testNms = ModelRegistry::resolveNmsThreshold();
        model.detect(&img, &results, false, testConf, testNms);   // infer 内部先 memset 再填充
        free(img.virt_addr);            // read_image 用 malloc/stbi 分配，成对释放

        const std::vector<std::string> &names = model.getClassNames();
        detCount = results.count;
        QStringList lines;
        lines << QString("模型: %1").arg(id)
              << QString("测试图: %1 (%2x%3)").arg(testImage).arg(img.width).arg(img.height)
              << QString("阈值: conf %1 / nms %2").arg(testConf, 0, 'f', 3).arg(testNms, 0, 'f', 3)
              << QString("检出目标: %1 个").arg(results.count);
        for (int i = 0; i < results.count && i < 15; ++i) {
            const object_detect_result &r = results.results[i];
            const QString cls = (r.cls_id >= 0 && r.cls_id < (int)names.size())
                ? QString::fromStdString(names[r.cls_id]) : QString("?");
            lines << QString("  %1  %2%  [%3,%4 - %5,%6]")
                         .arg(cls)
                         .arg(r.prop * 100.0, 0, 'f', 1)
                         .arg(r.box.left).arg(r.box.top)
                         .arg(r.box.right).arg(r.box.bottom);
        }
        if (results.count > 15)
            lines << QString("  ...（仅列前 15 个）");
        summary = lines.join("\n");
    } catch (const std::exception &e) {
        QApplication::restoreOverrideCursor();
        QMessageBox::warning(this, "模型加载失败", QString::fromUtf8(e.what()));
        log("model", QString("模型测试失败 %1: %2").arg(id).arg(e.what()));
        return;
    }
    QApplication::restoreOverrideCursor();
    QMessageBox::information(this, "模型测试结果", summary);
    log("model", QString("模型测试 %1: 检出 %2 个目标").arg(id).arg(detCount));
}

// ==========================================
// 阈值变化 -> 保存配置 + 日志
// ==========================================

/**
 * @brief 置信度阈值变化槽（全局档 = 回落链的底座）
 * 值没变就直接返回：save() 是持锁把整份 JSON 截断重写，而 valueChanged 是**每一步**
 * 触发一次（触屏上长按 ▼ 会连发）。隔壁通道地址编辑器同样是这个防抖口径。
 * 生效范围是所有"跟随全局"的槽位，所以推给全部通道，改动不需要重开流。
 */
