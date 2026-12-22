/**
 * @file frmmain_settings_channel.cpp
 * @brief 视频通道的选流、功能配置与配置热更新。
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
// channelSourceEdit: 通道号（0-based）→ "视频通道"分组框里的源地址输入框
//   .ui 里四行控件叫 lineEditCh1~4（1 基命名），程序内部一律 0 基，
//   换算只留这一处。
//   这四颗框已摘出布局并隐藏：选流由下拉负责（见 refreshChannelSourceCombos），
//   内联 source 那个键的值直接从 ConfigManager 读（channelInlineSource）。
//   控件本身留在 .ui 里不动 —— 摘出布局 + 隐藏就够了，不必改 Designer 里的对象名。
// ============================================================
QLineEdit *frmMain::channelSourceEdit(int channel) const
{
    switch (channel) {
    case 0: return ui->lineEditCh1;
    case 1: return ui->lineEditCh2;
    case 2: return ui->lineEditCh3;
    case 3: return ui->lineEditCh4;
    default: return nullptr;
    }
}


// ============================================================
// refreshChannelSourceCombos: 按当前 config 重灌四路"选流"下拉
// ============================================================
// 全程 blockSignals：这个函数只在"界面要跟配置对齐"时调用（建页、注册表改动、
// 清空），任何一次都不该被当成用户动作去写盘或重开流。
// ============================================================
void frmMain::refreshChannelSourceCombos()
{
    ConfigManager &cfg = ConfigManager::instance();
    const QList<VideoSourceCfg> streams = cfg.videoSources();
    for (int i = 0; i < 4; ++i) {
        QComboBox *combo = chSourceCombo_[i];
        if (!combo)
            continue;   // 设置页还没建起来（登录门在它之前），这里无事可做
        const QString curId = cfg.channelSourceId(i);
        const QString inlineUrl = cfg.channelInlineSource(i);
        combo->blockSignals(true);
        combo->clear();

        for (const VideoSourceCfg &s : streams) {
            // 显示 "id · 备注"：id 是唯一键，必须打头，否则两条备注相同的流长得一样。
            // 触屏设备没有悬停提示，流的完整参数在「视频流管理」弹窗里查看。
            combo->addItem(QStringLiteral("%1 · %2")
                               .arg(s.id, s.note.isEmpty() ? s.url : s.note), kPickStream);
            combo->setItemData(combo->count() - 1, s.id, kSrcRoleStreamId);
        }

        if (!curId.isEmpty() && cfg.videoSource(curId).url.isEmpty()) {
            // 悬空引用要显式列出来：这一路不开流，界面却看不出为什么，现场会去查摄像头。
            combo->addItem(QStringLiteral("流 %1 已不存在").arg(curId), kPickBroken);
            combo->setItemData(combo->count() - 1, curId, kSrcRoleStreamId);
        }
        if (!inlineUrl.isEmpty())
            combo->addItem(QStringLiteral("内联地址 %1").arg(inlineUrl), kPickInline);
        if (curId.isEmpty() && inlineUrl.isEmpty()) {
            combo->addItem(streams.isEmpty()
                    ? QStringLiteral("视频流库为空，请先建流")
                    : QStringLiteral("不选流"),
                kPickNone);
        }

        int sel = -1;
        for (int r = 0; r < combo->count(); ++r) {
            const int kind = combo->itemData(r, kSrcRoleKind).toInt();
            if (kind == kPickInline) {
                if (curId.isEmpty()) { sel = r; break; }   // 没引用注册表 → 当前就在用内联
                continue;
            }
            if (combo->itemData(r, kSrcRoleStreamId).toString() == curId) { sel = r; break; }
        }
        combo->setCurrentIndex(sel < 0 ? 0 : sel);
        combo->blockSignals(false);
    }
}

// ============================================================
// applyChannelSourceChoice: 用户在某一路的下拉里选了别的项
// ============================================================
// activated 在"重新点中当前项"时也会发，所以每个分支都先比值再动：
// 不判就会把"点了没改"变成一次停流 + 重开流。
// ============================================================
void frmMain::applyChannelSourceChoice(int channel)
{
    QComboBox *combo = chSourceCombo_[channel];
    if (!combo || combo->currentIndex() < 0)
        return;
    const int kind = combo->currentData(kSrcRoleKind).toInt();
    if (kind == kPickBroken)
        return;   // 只是把悬空状态显示出来，没有"切到悬空"这个动作

    ConfigManager &c = ConfigManager::instance();
    if (kind == kPickStream) {
        const QString id = combo->currentData(kSrcRoleStreamId).toString();
        if (c.channelSourceId(channel) == id)
            return;
        c.setChannelSourceId(channel, id);
        c.save();
        log("system", QStringLiteral("通道%1 已引用视频流 %2：%3")
                        .arg(channel + 1)
                        .arg(id, c.videoSource(id).url));
    } else {
        // 内联 / 不选流 都是"撤掉引用"，区别只在 config 里还留没留内联地址
        if (c.channelSourceId(channel).isEmpty())
            return;
        c.setChannelSourceId(channel, QString());
        c.save();
        log("system", kind == kPickInline
                ? QStringLiteral("通道%1 已改用内联地址：%2")
                      .arg(channel + 1).arg(c.channelInlineSource(channel))
                : QStringLiteral("通道%1 已不引用任何流，本路不开").arg(channel + 1));
    }
    refreshChannelFeatureButtons();
    applyChannelConfigNow(channel);
}

// ============================================================
// refreshChannelFeatureButtons: 按通道引用流的 features 重刷功能入口按钮
// ============================================================
void frmMain::refreshChannelFeatureButtons()
{
    ConfigManager &cfg = ConfigManager::instance();
    for (int ch = 0; ch < cfg.channelCount(); ++ch) {
        if (!chFeatureBtn_[ch])
            continue;
        const QString sid = cfg.channelSourceId(ch);
        const int n = sid.isEmpty() ? 0 : cfg.streamFeatures(sid).size();
        chFeatureBtn_[ch]->setText(QStringLiteral("功能 %1").arg(n));
    }
}

// ============================================================
// openChannelFeaturesDialog: 在通道设置里配置该流开启哪些任务
// ============================================================
void frmMain::openChannelFeaturesDialog(int channel)
{
    ConfigManager &cfg = ConfigManager::instance();
    const QString sid = cfg.channelSourceId(channel);
    if (sid.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("开启功能"),
                                 QStringLiteral("请先为该通道选择视频流"));
        return;
    }

    QStringList picked = cfg.streamFeatures(sid);
    QDialog dlg(this);
    dlg.setWindowTitle(QStringLiteral("通道%1 开启功能").arg(channel + 1));
    dlg.setMinimumSize(640, 480);
    dlg.resize(760, 560);
    auto *v = new QVBoxLayout(&dlg);

    QList<QCheckBox *> checks;
    for (const QString &task : ConfigManager::builtinTaskIds()) {
        if (task==ConfigManager::builtinTaskIds().first() || task=="ladder_guard")
            v->addWidget(new QLabel(task=="ladder_guard" ? tr("规则报警") : tr("目标检测")));
        auto *cb = new QCheckBox(ConfigManager::taskDisplayName(task));
        cb->setChecked(picked.contains(task));
        cb->setMinimumHeight(theme::TOUCH_FIELD_H);
        cb->setStyleSheet(theme::text(theme::TEXT, theme::FS_BODY));
        checks << cb;
        v->addWidget(cb);
    }

    auto *box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    box->button(QDialogButtonBox::Ok)->setText(QStringLiteral("确定"));
    box->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
    connect(box, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(box, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    v->addWidget(box);

    if (dlg.exec() != QDialog::Accepted)
        return;

    QStringList next;
    for (int i = 0; i < checks.size(); ++i) {
        if (checks.at(i)->isChecked())
            next << ConfigManager::builtinTaskIds().at(i);
    }
    if (next == picked)
        return;
    cfg.setStreamFeatures(sid, next);
    cfg.save();
    refreshChannelFeatureButtons();
    QStringList names;
    for (const QString &t : next)
        names << ConfigManager::taskDisplayName(t);
    log("system", QStringLiteral("视频流 %1 开启功能: %2")
                      .arg(sid, names.isEmpty() ? QStringLiteral("无")
                                                : names.join(QStringLiteral("、"))));
    // 功能变了 = 槽位可能增删；所有引用这条流的通道都要整路重开
    for (int ch = 0; ch < cfg.channelCount(); ++ch)
        if (cfg.channelSourceId(ch) == sid)
            applyChannelConfigNow(ch);
}

// ============================================================
// openStreamManager: 打开"视频流管理"对话框，落盘后重开受影响的那几路
// ============================================================
void frmMain::openStreamManager()
{
    ConfigManager &cfg = ConfigManager::instance();
    // 先记住每路当前引用的是哪条流：对话框里删一条流时，ConfigManager 会把引用它的
    // source_id 一起清掉，事后再拿"当前引用"去比对就找不到受影响的那一路了。
    QString before[4];
    for (int i = 0; i < 4; ++i)
        before[i] = cfg.channelSourceId(i);

    StreamEditorDialog dlg(this);
    if (dlg.exec() != QDialog::Accepted)
        return;   // 取消：改的是工作副本，注册表一个字节都没动

    const QStringList touched = dlg.touchedSourceIds();
    refreshChannelSourceCombos();
    refreshChannelFeatureButtons();
    if (touched.isEmpty())
        return;
    for (int i = 0; i < 4; ++i) {
        // 引用变了（被删流连带清空）或引用的那条流被改过 → 整路重开
        if (before[i] != cfg.channelSourceId(i) || touched.contains(before[i]))
            applyChannelConfigNow(i);
    }
}

// ============================================================
// applyChannelConfigNow: 让某一路按当前 config 重新拉起来
// ============================================================
// 语义是"重开本路"：停解码线程 → 释放该路全部推理任务 → 按 config 重新开流。
// 下一次 start() 里 buildCascadeTasks() 见 tasks_ 为空，就会按新配置重建槽位
// （数量、顺序、类名表、报警类别、围栏前置告警全部重算一遍）。
//
// 为什么不在跑着的解码线程里原地增删槽位：stop/signalStop/waitForStop 都从
// GUI 线程遍历 tasks_，解码线程同时也在读它，改形状只允许发生在解码循环
// 已退出之后 —— 所以整条热更新路径都必须"先停干净，再动容器"。
//
// 这里的阻塞是刻意的：waitForStop 有界（3s + 10s + 1.5s×槽位），正常 <1 秒。
// 所以日志必须先打再停，否则现场只看到"点了没反应"。
//
// 前提：调用方已把改动写进 ConfigManager 并 save()，本函数只读配置、不写。
// ============================================================
void frmMain::applyChannelConfigNow(int channel)
{
    PlayerWidget *pw = videoWindow ? videoWindow->playerWidget(channel) : nullptr;
    FFmpegVideoDecoder *dec = pw ? pw->decoder() : nullptr;
    if (!dec) {
        log("system", QStringLiteral("通道%1 没有解码器，配置将在下次开流时生效").arg(channel + 1));
        return;
    }

    log("system", QStringLiteral("通道%1 正按新配置重开本路…").arg(channel + 1));
    pw->signalStop();
    pw->waitForStop();
    if (dec->isLoopAlive()) {
        // 上一轮解码卡在驱动里没退（此时 releaseTasks/start 都不安全）：交给下一次点击
        log("system", QStringLiteral("通道%1 解码线程仍在退出中，本次重开已跳过，配置已保存")
                            .arg(channel + 1));
        return;
    }
    dec->releaseTasks();
    if (!streamsRunning_) return;

    ConfigManager &cfg = ConfigManager::instance();
    // 解析整条流（不只是地址）：这一路重开时要带走的是 type/尺寸/帧率/loop/超时/重连，
    // 只取 url 的话注册表里改这些参数就得重启才生效——而"改了不生效"正是本仓最忌讳的假开关。
    const VideoSourceCfg source = cfg.resolveChannelSource(channel);
    const QStringList ids = cfg.channelEffectiveModelIds(channel);
    if (!cfg.channelEnabled(channel))
        log("system", QStringLiteral("通道%1 已停用，本路不开流").arg(channel + 1));
    else if (source.url.isEmpty())
        log("system", QStringLiteral("通道%1 没有可用的视频流，未配置或 source_id 悬空，本路不开流")
                          .arg(channel + 1));
    else {
        videoWindow->openVideo(channel, source);
        log("system", QStringLiteral("通道%1 已重开: %2%3 ｜ 模型 %4")
                            .arg(channel + 1)
                            .arg(source.url)
                            .arg(source.id.isEmpty()
                                     ? QString()
                                     : QStringLiteral("流 %1").arg(source.id))
                            .arg(ids.isEmpty() ? QStringLiteral("未配置，回退库内默认模型")
                                               : ids.join(QStringLiteral(" → "))));
    }
    // 重建后刷新界面显示的推理线程数。
    if (ui->labThreadsVal)
        ui->labThreadsVal->setText(QString("%1 路（Σ各通道模型）").arg(configuredTaskCount()));

    // 上面两个"本路不开流"的分支只打了日志，四宫格那边没有任何回调 ——
    // 不刷一次的话，格子会一直挂着停用前的"通道N 信号中断"，
    // 用户看不到"未启用/未配置地址"这两种他刚刚亲手设的态。
    if (pw) pw->updatePlaceholder();
}

// ============================================================
// pushSlotParamsToChannel: 把当前配置解析出的槽位运行期参数推给某一路
// ============================================================
// 报警类别与置信度是同一类东西：都是"不改槽位数、下一帧就该生效"的每槽参数，
// 所以走同一条在线换通路（一次 resolveChannelSlots + 一次 updateSlotParams），
// 不是一个改动一个函数——两套快照早晚各说各话。
// 返回 false 有两种含义：该路没在跑、或形状不符已转整路重开，调用方按日志区分。
// ============================================================
bool frmMain::pushSlotParamsToChannel(int ch)
{
    PlayerWidget *pw = videoWindow ? videoWindow->playerWidget(ch) : nullptr;
    FFmpegVideoDecoder *dec = pw ? pw->decoder() : nullptr;
    if (!dec)
        return false;

    std::vector<SlotRuntimeParam> params;
    // 变量名不能叫 slots：Qt 把 slots 定义成宏（qobjectdefs.h）
    const QList<ResolvedSlot> resolved = ModelRegistry::resolveChannelSlots(ch);
    params.reserve(resolved.size());
    for (const ResolvedSlot &s : resolved) {
        SlotRuntimeParam p;
        p.alarmClasses = s.alarmClasses;
        p.confThreshold = s.confThreshold;
        p.nmsThreshold = s.nmsThreshold;
        params.push_back(p);
    }
    if (dec->updateSlotParams(params))
        return true;

    if (dec->isLoopAlive()) {
        log("system", QStringLiteral("通道%1 的槽位数与配置不一致，本路按新配置重开").arg(ch + 1));
        applyChannelConfigNow(ch);
        return false;
    }
    // 该路当前未运行。stop() 不清 tasks_，buildCascadeTasks() 见 tasks_ 非空即早退，
    // 因此停过但未释放的路会以原有参数重跑。
    return false;
}

// ============================================================
// applyModelParamsNow: 某模型的报警类别 / 置信度改动即时生效
// ============================================================
// 两者都不动模型、不动槽位数，可以在解码线程继续跑的同时换掉：解码器每帧在锁内
// 拷一份运行期参数，既构造报警上下文、也填进 TaskData 的阈值，下一帧起就是新值。
// 只碰"引用该模型的通道"，其余路与本条改动无关。
// ============================================================
void frmMain::applyModelParamsNow(const QString &libId)
{
    ConfigManager &cfg = ConfigManager::instance();
    const QList<int> users = cfg.modelParamUsers(libId);
    if (users.isEmpty()) {
        log("system", QStringLiteral("模型 %1 当前没有通道引用，参数将在它被勾上时生效").arg(libId));
        return;
    }

    QStringList live;
    for (int ch : users) {
        if (pushSlotParamsToChannel(ch))
            live << QString::number(ch + 1);
    }
    if (!live.isEmpty())
        log("system", QStringLiteral("模型参数报警类别与置信度已即时生效，无需重开流: 通道%1")
                      .arg(live.join(QStringLiteral("、"))));
}

// ============================================================
// applyGlobalThresholdNow: 全局阈值改动推给所有通道
// ============================================================
// 改的是回落链的底座，所以受影响的是"所有没做每模型覆盖的槽位"——范围按模型枚举
// 数不出来（缺键的模型根本没有条目），只能整通道推。
// ============================================================
void frmMain::applyGlobalThresholdNow()
{
    QStringList live;
    for (int ch = 0; ch < ConfigManager::instance().channelCount(); ++ch) {
        if (pushSlotParamsToChannel(ch))
            live << QString::number(ch + 1);
    }
    if (!live.isEmpty())
        log("system", QStringLiteral("检测阈值已即时生效，无需重开流: 通道%1")
                      .arg(live.join(QStringLiteral("、"))));
}

// ============================================================
// settingsTabLayout: 调试设置页第 idx 个页签滚动区的内容布局
//   对应 initDebugPage 创建的"顶部 QTabWidget + 每页一个 QScrollArea"结构：
//   分组框一律往对应页的这个布局里插（尾部是 stretch，插 count-1 位）。
//   布局由 initDebugPage 建好后存进成员；拿不到返回 nullptr，调用方按 qWarning 兜底。
// ============================================================
