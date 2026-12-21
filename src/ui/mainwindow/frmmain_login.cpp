/**
 * @file frmmain_login.cpp
 * @brief 扫码登录门禁、四路视频流控制与会话角标。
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

// ==========================================
// 扫码登录门
// ==========================================
//
// 登录门是 stackedWidget 的第 0 页，frmMain 只构造一次。
// 门控制四路检测与报警产生；GB28181 与 WebSocket 连接按配置独立运行。

/**
 * @brief 开门：按当前配置把该开的通道拉起来（幂等）
 *
 * 调用点为 onLoginSucceeded()，与 stopAllStreams() 成对，由 streamsRunning_ 守卫。
 * 前提：ConfigManager::load() 已完成（initForm 第 9 步）。
 * 以下场景只记日志并在四宫格显示占位：
 *   - channelEnabled(ch)==false → 整路不开；
 *   - resolveChannelSource(ch) 解析不出地址（未配置，或 source_id 悬空）→ 不开，
 *     悬空告警由 openVideo 那侧统一打，避免两处各说一套。
 * 通道数取 cfg.channelCount()。本函数在 GUI 线程逐个调用 openVideo()，
 * 解码器内部起线程、不阻塞等待；日志中的"已开流 N 路"表示已提交。
 * 若上一轮 stop 超时遗弃了解码线程，start() 会拒绝重启，需通过
 * applyChannelConfigNow() 重试。
 */
void frmMain::startAllStreams()
{
    if (streamsRunning_) {
        log("system", "四路已在运行，忽略重复的 startAllStreams()");
        return;
    }

    // 必须在 config 加载之后（initForm 第 9 步）；登录成功时这个条件早已满足。
    // enabled=false 的通道留空，四宫格显示"未开流"。运行中改这个开关（以及模型列表）
    // 不需要重启：设置页会经 applyChannelConfigNow() 重开该路。
    ConfigManager &cfg = ConfigManager::instance();
    int opened = 0;
    for (int ch = 0; ch < cfg.channelCount(); ++ch) {
        if (!cfg.channelEnabled(ch))
            continue;
        // 流地址统一由 resolveChannelSource() 解析，解析不出地址时跳过该路。
        const VideoSourceCfg source = cfg.resolveChannelSource(ch);
        if (source.url.isEmpty())
            continue;
        videoWindow->openVideo(ch, source);
        ++opened;
    }
    streamsRunning_ = true;
    log("system", QString("登录后可用，已开流 %1 路（共 %2 路）")
                      .arg(opened).arg(cfg.channelCount()));
}

/**
 * @brief 停看板刷新 + 两阶段停四路解码（退出登录与关窗共用同一段）
 *
 * 只在 GUI 线程调用，会阻塞界面直到四路退出（单路有界，驱动卡住时更久）。
 * streamsRunning_ 为 false 时直接返回，closeEvent 与退出登录连续调用只停一次。
 * 先停止看板刷新，再分两阶段停止四路解码；看板下次切页时由 showEvent 自行重启。
 * 四路对应 .ui 中的四个 PlayerWidget。
 */
void frmMain::stopAllStreams()
{
    // 停止时序（两阶段并行停止，避免串行等待导致关闭时间叠加）：
    // 1. signalStop: 通知所有解码器退出（不阻塞）
    // 2. waitForStop: 等待所有解码线程实际退出
    // 4 路解码器并行退出，总等待时间约为单路最长耗时
    if (!streamsRunning_) {
        return;   // 未开流或已停流
    }

    // 停止看板刷新，切页时由 showEvent 重启
    if (dashboardWidget_) {
        dashboardWidget_->stop();
    }

    if (videoWindow) {
        for (int ch = 0; ch < 4; ch++) {
            PlayerWidget *pw = videoWindow->playerWidget(ch);
            if (pw) {
                pw->signalStop();
            }
        }
        for (int ch = 0; ch < 4; ch++) {
            PlayerWidget *pw = videoWindow->playerWidget(ch);
            if (pw) {
                pw->waitForStop();
            }
        }
    }
    streamsRunning_ = false;
}

/**
 * @brief 合门：显示登录页、收起标题栏、清掉登录态显示
 *
 * 调用点为构造的最后一步与退出登录后。login_ 由 initNewPages() 创建，为空时直接返回。
 * 标题栏 widgetTitle 与 stackedWidget 平级，登录页无法覆盖，因此整体隐藏；
 * 智能识别页与扫码器共用摄像头设备节点。
 * 程序级退出由登录页「退出程序」按钮提供。
 */
void frmMain::showLoginGate()
{
    if (!login_) {
        return;
    }

    if (ui->widgetTitle) {
        ui->widgetTitle->hide();
    }
    // 登录人角标随标题栏隐藏，并在此复位未登录状态。
    updateSessionBadge();

    ui->stackedWidget->setCurrentWidget(login_);
}

/**
 * @brief 按当前会话刷新标题栏右上角的登录人角标
 *
 * 只在 GUI 线程调用。sessionBadge_ 是 widgetTitle 的直接子件，不在 widgetTop 内，
 * 因此合门/开门时需单独刷新。文本只显示负责人姓名，其余字段见 ConstructionDetailDialog；
 * 未登录时整颗隐藏。
 */
void frmMain::updateSessionBadge()
{
    if (!sessionBadge_) {
        return;
    }
    const session::ConstructionInfo info = session::ConstructionSession::instance().snapshot();
    if (!session::ConstructionSession::instance().isLoggedIn()) {
        sessionBadge_->hide();
        return;
    }
    // 只显示姓名，避免与导航行争用横向空间导致截字。
    auto font=sessionBadge_->font();
    font.setPixelSize(26);
    const auto name=session::ConstructionInfo::display(info.personName);
    sessionBadge_->setToolTip(name);
    sessionBadge_->setText(QFontMetrics(font).elidedText(name,Qt::ElideRight,155));
    sessionBadge_->show();
    sessionBadge_->raise();
}

/**
 * @brief 点登录人角标 → 弹出当前施工信息详情框
 *
 * dialog 是栈上对象，函数返回即析构。详情框只置 logoutRequested 标志，
 * 登出在 exec() 返回之后执行，避免两层模态。本函数只在已登录时触发。
 */
void frmMain::openSessionDetail()
{
    ConstructionDetailDialog dialog(this);
    const auto task = session::ConstructionSession::instance().snapshot().taskId;
    const int result = dialog.exec();
    if (task.isEmpty() || session::ConstructionSession::instance().snapshot().taskId != task) return;
    if (result == QDialog::Accepted) {
        ui->pageSettings->setProperty("returnPage", ui->stackedWidget->currentIndex());
        ui->stackedWidget->setCurrentWidget(ui->pageSettings);
    } else if (dialog.logoutRequested()) {
        onLogoutRequested();
    }
}

/**
 * @brief 开门：登录成功（扫码或测试登录同一条路径）后的恢复动作
 *
 * 由 LoginWidget::loginSucceeded 触发（GUI 线程；扫码器也在 GUI 线程的模态框里跑）。
 * 先恢复登录人和围栏。登录广播按施工计划恢复阶段后再切页，避免闪过监控页。
 */
void frmMain::onLoginSucceeded()
{
    updateSessionBadge();
    stopAllStreams();
    // 登录后切到该施工计划的围栏（DB 里按 taskId 存的那批）；
    // 未登录时内存里没有围栏，登录后才加载并驱动检测。
    geofence::FenceManager::instance().reloadForTask(
        session::ConstructionSession::instance().snapshot().taskId);
    // 围栏管理页跟着换任务：它按当前会话的 taskId 读 Pad 围栏库。
    if (fenceManageWidget_) fenceManageWidget_->refresh();
    log("system", QString("扫码登录成功：%1")
                      .arg(session::ConstructionSession::instance().summary()));
}

/**
 * @brief 导航「退出登录」：确认 → 停流 → 清限流窗口 → 登出 → 合门
 *
 * 进程**不死**，只回到登录页（纯 Kiosk 下这是用户侧唯一的退出动作）。
 * 清什么：四路解码、AlarmManager 的限流内存 map、会话、上一班的 toast 与角标显示。
 * 保留 DB 历史与 data/alarms 文件（归属在 makeAlarmRecord() 时确定）、
 * 围栏 DB 数据（按 taskId 保存，下次同任务登录可恢复），以及 WsClient 连接与
 * 待发上行队列（报警归属在产生时确定，发送时不回查会话）。
 * 内存围栏通过 reloadForTask("") 清空。
 * resetThrottles() 清除限流窗口，避免重登后窗口期内的首条报警被吞掉。
 * stopAllStreams() 会阻塞 GUI 数秒；确认框按主窗所在屏居中。
 */
void frmMain::onLogoutRequested()
{
    const auto task = session::ConstructionSession::instance().snapshot().taskId;
    // 退出登录会停四路检测，属于不可逆的高代价操作：用大按钮确认框、
    // 默认落在"取消"，避免导航时误触把整条监控链断掉。
    if (QtHelper::askConfirm(nullptr, tr("退出登录"),
                             tr("退出登录后将停止视频检测，直到重新扫码登录。\n确认退出登录吗？"),
                             true)
        != QMessageBox::Ok) {
        return;
    }

    if (!task.isEmpty() && session::ConstructionSession::instance().snapshot().taskId == task) clearWorkflowSession();
}

void frmMain::clearWorkflowSession()
{
    stopAllStreams();
    // 限流窗口是内存态，登出时清除，避免重登后首条报警被吞掉。
    AlarmManager::instance().resetThrottles();
    session::ConstructionSession::instance().logout();
    // 登出后清空内存围栏：未登录不驱动检测，但 DB 里的历史仍在、同 task 再登可恢复。
    geofence::FenceManager::instance().reloadForTask(QString());

    // 收掉悬浮提示，避免登录页继续显示上一班的报警
    if (toastTimer_) {
        toastTimer_->stop();
    }
    if (alarmToast_) {
        alarmToast_->hide();
    }

    showLoginGate();
    log("system", "已退出登录：四路已停、限流窗口已清、施工信息已作废");
}
