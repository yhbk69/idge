/**
 * @file frmmain_settings_rules.cpp
 * @brief 围栏、登高守护与动火监护的配置界面。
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

void frmMain::initGeofenceUi()
{
    ConfigManager &cfg = ConfigManager::instance();
    QVBoxLayout *contentLayout = settingsTabLayout(kTabAlarmRules);
    if (!contentLayout) {
        qWarning() << "initGeofenceUi: 报警规则页布局未找到，围栏分组未加入";
        return;
    }

    QGroupBox *group = new QGroupBox("电子围栏");
    group->setStyleSheet(theme::panel(theme::PANEL));
    QGridLayout *gl = new QGridLayout(group);
    gl->setHorizontalSpacing(10);
    gl->setVerticalSpacing(6);

    QLabel *labCls = new QLabel(QStringLiteral("围栏类别:"));
    labCls->setMinimumWidth(120);
    gl->addWidget(labCls, 0, 0);

    QComboBox *clsCombo = new QComboBox;
    clsCombo->setStyleSheet(theme::field(theme::PANEL));
    // 弹层行高 + 不吃滚轮：这一颗改的是"围栏拿哪个类别去比对检测结果"，
    // 滚一下就把围栏判据换掉并当场写盘，和模型参数表里那颗置信度下拉同一类事故。
    theme::makeComboTouch(clsCombo);
    // 候选 = 四个通道用到的模型类名并集（围栏只看这一路能不能产出该类别）
    QStringList candidates;
    for (int ch = 0; ch < cfg.channelCount(); ++ch) {
        const QStringList ids = cfg.channelEffectiveModelIds(ch);
        for (const QString &id : ids) {
            const ModelMeta m = ModelRegistry::instance().meta(id);
            for (const QString &c : m.classes)
                if (!candidates.contains(c)) candidates << c;
        }
    }
    const QString curCls = cfg.geofenceAlarmClass();
    if (!candidates.contains(curCls)) candidates.prepend(curCls);
    clsCombo->addItems(candidates);
    clsCombo->setCurrentText(curCls);
    gl->addWidget(clsCombo, 0, 1);

    QLabel *labThrottle = new QLabel(QStringLiteral("同一目标跟踪保留时间（秒）"));
    labThrottle->setMinimumWidth(260);
    gl->addWidget(labThrottle, 1, 0);

    QSpinBox *throttleSpin = new QSpinBox;
    // 1..600 秒（10 分钟）是本目录给的可选档。⚠ 已知不一致：手改 JSON 写出范围外的值
    // （例如 5000）时，setValue() 会被 QSpinBox **静默夹到 600**，而 connect 在这行之后，
    // 所以 config 里仍是 5000、界面显示 600 —— 判定端读的是 config，表现就是
    // "界面上 10 分钟、实际半小时才报一次"。要支持更宽的窗口得先抬这个上限。
    throttleSpin->setRange(1, 600);
    throttleSpin->setValue(cfg.geofenceThrottleSeconds());
    throttleSpin->setStyleSheet(theme::field(theme::PANEL));
    gl->addWidget(throttleSpin, 1, 1);

    // NOTE: 这两条链与设置页其余下拉的口径**不一样**：其余连 activated（只有用户动作才发），
    // 这里连的是 currentTextChanged / valueChanged，程序化灌值同样会发。
    // 当前成立的前提是"所有 addItems/setCurrentText/setValue 都排在 connect 之前"。
    // 以后若要在本函数后半段（或模型库变更后）重灌一次候选，必须 blockSignals 包住，
    // 否则每次刷新都白写一次盘（ConfigManager::save() 是持锁整份 JSON 截断重写、非原子），
    // 2026-10-31 板上就是按 mtime 抓出过这类重复写盘。
    connect(clsCombo, &QComboBox::currentTextChanged, this, [this](const QString &cls) {
        ConfigManager &c = ConfigManager::instance();
        c.setGeofenceAlarmClass(cls.trimmed());
        c.save();
        geofence::FenceManager::instance().loadFromConfig();
        log("fence", QStringLiteral("围栏类别: %1").arg(cls.trimmed()));
    });
    connect(throttleSpin, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int seconds) {
        ConfigManager &c = ConfigManager::instance();
        c.setGeofenceThrottleSeconds(seconds);
        c.save();
        log("fence", QStringLiteral("围栏报警最小间隔: %1 秒").arg(seconds));
    });

    contentLayout->insertWidget(contentLayout->count() - 1, group);
}

// ============================================================
// initLadderGuardUi: 登高守护配置区
//   判据 = 梯上有人（攀爬者）且梯下无人看护（扶梯人）持续超过宽限期。
//   需要本通道级联里同时挂梯子模型（类名含 ladder）和人模型
//   （worker/person/people/pedestrian），缺一个守护就不激活。
//   解码线程逐帧读取配置，这里改完即生效。
// ============================================================
void frmMain::initLadderGuardUi()
{
    ConfigManager &cfg = ConfigManager::instance();
    QVBoxLayout *contentLayout = settingsTabLayout(kTabAlarmRules);
    if (!contentLayout) {
        qWarning() << "initLadderGuardUi: 报警规则页布局未找到，登高守护分组未加入";
        return;
    }

    QGroupBox *group = new QGroupBox("登高守护");
    group->setStyleSheet(theme::panel(theme::PANEL));
    QGridLayout *gl = new QGridLayout(group);
    gl->setHorizontalSpacing(10);
    gl->setVerticalSpacing(6);

    QCheckBox *enableBox = new QCheckBox("启用");
    enableBox->setChecked(cfg.ladderguardEnabled());
    enableBox->setMinimumHeight(theme::TOUCH_FIELD_H);
    enableBox->setStyleSheet(theme::text(theme::TEXT, theme::FS_BODY));
    gl->addWidget(enableBox, 0, 0, 1, 2);

    QLabel *labGrace = new QLabel(QStringLiteral("告警宽限 秒:"));
    labGrace->setMinimumWidth(180);
    gl->addWidget(labGrace, 1, 0);

    QDoubleSpinBox *graceSpin = new QDoubleSpinBox;
    graceSpin->setRange(0.5, 60.0);
    graceSpin->setDecimals(1);
    graceSpin->setSingleStep(0.5);
    graceSpin->setValue(cfg.ladderguardGraceSeconds());
    graceSpin->setStyleSheet(theme::field(theme::PANEL));
    gl->addWidget(graceSpin, 1, 1);

    QLabel *labClear = new QLabel(QStringLiteral("消警确认 秒:"));
    labClear->setMinimumWidth(180);
    gl->addWidget(labClear, 2, 0);

    QDoubleSpinBox *clearSpin = new QDoubleSpinBox;
    clearSpin->setRange(0.5, 60.0);
    clearSpin->setDecimals(1);
    clearSpin->setSingleStep(0.5);
    clearSpin->setValue(cfg.ladderguardClearSeconds());
    clearSpin->setStyleSheet(theme::field(theme::PANEL));
    gl->addWidget(clearSpin, 2, 1);

    // 与 initGeofenceUi 同一口径：connect 排在所有程序化灌值之后，
    // toggled/valueChanged 程序化触发也会发，先灌值后连线才不会白写盘。
    connect(enableBox, &QCheckBox::toggled, this, [this](bool on) {
        ConfigManager &c = ConfigManager::instance();
        c.setLadderguardEnabled(on);
        c.save();
        log("ladderguard", QStringLiteral("登高守护: %1").arg(on ? "启用" : "停用"));
    });
    connect(graceSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double v) {
        ConfigManager &c = ConfigManager::instance();
        c.setLadderguardGraceSeconds(v);
        c.save();
        log("ladderguard", QStringLiteral("登高守护告警宽限: %1 秒").arg(v));
    });
    connect(clearSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double v) {
        ConfigManager &c = ConfigManager::instance();
        c.setLadderguardClearSeconds(v);
        c.save();
        log("ladderguard", QStringLiteral("登高守护消警确认: %1 秒").arg(v));
    });

    contentLayout->insertWidget(contentLayout->count() - 1, group);
}

// ============================================================
// initFireGuardUi: 动火监护配置区
//   判据 = 画面有明火/烟雾（动火作业）且在场人数不足 minPersons 持续超过宽限期。
//   需要本通道级联里同时挂明火类模型（类名含 fire/smoke/flame）和人模型，
//   缺一个守护就不激活。报的是 fire_no_watcher，与普通"明火"检测分开。
//   解码线程逐帧读取配置，这里改完即生效。
// ============================================================
void frmMain::initFireGuardUi()
{
    ConfigManager &cfg = ConfigManager::instance();
    QVBoxLayout *contentLayout = settingsTabLayout(kTabAlarmRules);
    if (!contentLayout) {
        qWarning() << "initFireGuardUi: 报警规则页布局未找到，动火监护分组未加入";
        return;
    }

    QGroupBox *group = new QGroupBox("动火监护");
    group->setStyleSheet(theme::panel(theme::PANEL));
    QGridLayout *gl = new QGridLayout(group);
    gl->setHorizontalSpacing(10);
    gl->setVerticalSpacing(6);

    QCheckBox *enableBox = new QCheckBox("启用");
    enableBox->setChecked(cfg.fireguardEnabled());
    enableBox->setMinimumHeight(theme::TOUCH_FIELD_H);
    enableBox->setStyleSheet(theme::text(theme::TEXT, theme::FS_BODY));
    gl->addWidget(enableBox, 0, 0, 1, 2);

    QLabel *labPersons = new QLabel(QStringLiteral("最少在场人数:"));
    labPersons->setMinimumWidth(160);
    gl->addWidget(labPersons, 1, 0);

    QSpinBox *personSpin = new QSpinBox;
    personSpin->setRange(1, 10);
    personSpin->setValue(cfg.fireguardMinPersons());
    personSpin->setStyleSheet(theme::field(theme::PANEL));
    gl->addWidget(personSpin, 1, 1);

    QLabel *labGrace = new QLabel(QStringLiteral("告警宽限 秒:"));
    labGrace->setMinimumWidth(180);
    gl->addWidget(labGrace, 2, 0);

    QDoubleSpinBox *graceSpin = new QDoubleSpinBox;
    graceSpin->setRange(0.5, 60.0);
    graceSpin->setDecimals(1);
    graceSpin->setSingleStep(0.5);
    graceSpin->setValue(cfg.fireguardGraceSeconds());
    graceSpin->setStyleSheet(theme::field(theme::PANEL));
    gl->addWidget(graceSpin, 2, 1);

    QLabel *labClear = new QLabel(QStringLiteral("消警确认 秒:"));
    labClear->setMinimumWidth(180);
    gl->addWidget(labClear, 3, 0);

    QDoubleSpinBox *clearSpin = new QDoubleSpinBox;
    clearSpin->setRange(0.5, 60.0);
    clearSpin->setDecimals(1);
    clearSpin->setSingleStep(0.5);
    clearSpin->setValue(cfg.fireguardClearSeconds());
    clearSpin->setStyleSheet(theme::field(theme::PANEL));
    gl->addWidget(clearSpin, 3, 1);

    // 与 initLadderGuardUi 同一口径：先灌值、后连信号，避免程序化触发写盘。
    connect(enableBox, &QCheckBox::toggled, this, [this](bool on) {
        ConfigManager &c = ConfigManager::instance();
        c.setFireguardEnabled(on);
        c.save();
        log("fireguard", QStringLiteral("动火监护: %1").arg(on ? "启用" : "停用"));
    });
    connect(personSpin, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int v) {
        ConfigManager &c = ConfigManager::instance();
        c.setFireguardMinPersons(v);
        c.save();
        log("fireguard", QStringLiteral("动火监护最少在场人数: %1").arg(v));
    });
    connect(graceSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double v) {
        ConfigManager &c = ConfigManager::instance();
        c.setFireguardGraceSeconds(v);
        c.save();
        log("fireguard", QStringLiteral("动火监护告警宽限: %1 秒").arg(v));
    });
    connect(clearSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double v) {
        ConfigManager &c = ConfigManager::instance();
        c.setFireguardClearSeconds(v);
        c.save();
        log("fireguard", QStringLiteral("动火监护消警确认: %1 秒").arg(v));
    });

    contentLayout->insertWidget(contentLayout->count() - 1, group);
}

// ============================================================
// initModelLibraryUi: 模型库管理区（P2）
//   位置：设置页"模型"页签，模型管理表之后
//   构成：工具行（刷新/导入/测试/更新/回滚/删除） + 只读表格
// ============================================================
