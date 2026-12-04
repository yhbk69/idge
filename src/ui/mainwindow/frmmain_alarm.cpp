/**
 * @file frmmain_alarm.cpp
 * @brief 报警的悬浮提示、角标与 WebSocket 报警处理。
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

/**
 * @brief 显示一条悬浮报警提示（右下角 toast）
 * @param alarm 报警记录；channel 是 0-based，文案里 +1 显示
 *
 * 线程：槽经队列连接在 GUI 线程执行（发方是解码线程的 storeAndNotify）。
 * 文案区分围栏闯入禁区、围栏离岗与类别检测三种情形，不显示负责人。
 * toast 位置按当前窗口尺寸取右下角，全屏切换后由下一条报警重新定位。
 * 3s 单发定时器在连发时只显示最后一条；alarmTime 解析失败时时间段为空。
 */
void frmMain::showAlarmToast(const AlarmRecord &alarm)
{
    if (!alarmToast_) return;

    QDateTime dt = QDateTime::fromString(alarm.alarmTime, Qt::ISODate);
    // 围栏事件按 alarmType 区分闯入禁区与离岗，类别事件按检测类别显示。
    QString head;
    if (alarm.isFenceAlarm) {
        head = alarm.alarmType == QLatin1String("fence_out")
            ? QString("⚠ 通道%1 离岗（在岗区域外） %2").arg(alarm.channel + 1)
                  .arg(alarm_labels::classNameZh(alarm.className))
            : QString("⚠ 通道%1 闯入禁区 %2").arg(alarm.channel + 1)
                  .arg(alarm_labels::classNameZh(alarm.className));
    } else {
        head = QString("⚠ 通道%1 检测到 %2").arg(alarm.channel + 1)
                   .arg(alarm_labels::classNameZh(alarm.className));
    }
    // 提示内容只含事件本身。
    alarmToast_->setText(QString("%1 (%2%)  %3")
        .arg(head)
        .arg(alarm.confidence * 100, 0, 'f', 1)
        .arg(dt.toString("HH:mm:ss")));
    alarmToast_->adjustSize();
    // 右下角悬浮显示
    int x = this->width() - alarmToast_->width() - 20;
    int y = this->height() - alarmToast_->height() - 20;
    alarmToast_->move(x > 0 ? x : 0, y > 0 ? y : 0);
    alarmToast_->show();
    alarmToast_->raise();
    toastTimer_->start(3000);

    // 新报警到达时若正在看报警页也刷新（列表内部已自行刷新）
    updateAlarmBadge();
}

/**
 * @brief 刷新导航「报警数据」按钮上的未确认角标
 *
 * 数据源是 AlarmManager::unacknowledgedCount()（内存窗口内的计数）。
 * 大于 99 显示 99，以免撑破角标；位置按 btnEquipCheck 当前宽度计算；
 * 计数为 0 时隐藏角标。
 * 调用点有四处：statsUpdated 信号、VideoAlarmWidget::alarmUpdated（面板刷新一并带上）、
 * 新报警到达（showAlarmToast 末尾）、initNewPages 末尾的首次刷新。
 */
void frmMain::updateAlarmBadge()
{
    if (!alarmBadge_) return;
    int unack = AlarmManager::instance().unacknowledgedCount();
    if (unack > 0) {
        alarmBadge_->setText(QString::number(unack > 99 ? 99 : unack));
        alarmBadge_->adjustSize();
        // 定位到按钮右上角。y=0 不是随手写的：导航钮 72 高、文字居中占 24~48，
        // 角标高 24 贴在 0~24 正好与文字上下相切，压不到"报警数据"四个字。
        int bw = ui->btnEquipCheck->width();
        alarmBadge_->move(bw - alarmBadge_->width() - 4, 0);
        alarmBadge_->show();
        alarmBadge_->raise();
    } else {
        alarmBadge_->hide();
    }
}

/**
 * @brief 处理对端（Aibox 服务端）经 WebSocket 下发的一条报警
 * @param data 报警 JSON：alarm_id / alarm_type / timestamp / image_url / video_url
 *
 * 本槽记录日志并回 ack，不写入本机报警列表。
 * alarm_id 为空时不回 ack；timestamp 字段当前未使用（Q_UNUSED）。
 */
void frmMain::onWsAlarmReceived(const QJsonObject &data)
{
    QString alarmId = data["alarm_id"].toString();
    QString alarmType = data["alarm_type"].toString();
    long timestamp = static_cast<long>(data["timestamp"].toDouble());
    QString imageUrl = data["image_url"].toString();
    QString videoUrl = data["video_url"].toString();

    log("alarm", QString("WebSocket 报警: %1 (编号: %2)").arg(alarmType).arg(alarmId));

    if (!imageUrl.isEmpty()) {
        log("info", QString("  截图: %1").arg(imageUrl));
    }
    if (!videoUrl.isEmpty()) {
        log("info", QString("  视频: %1").arg(videoUrl));
    }

    // 发送 ack 确认
    if (!alarmId.isEmpty()) {
        WsClient::instance().sendAck(alarmId);
    }

    Q_UNUSED(timestamp);
}
