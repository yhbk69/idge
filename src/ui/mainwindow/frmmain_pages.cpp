#include <QUuid>
#include <QJsonDocument>
/**
 * @file frmmain_pages.cpp
 * @brief 主窗口动态页面装配与跨域信号连接。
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
 * @brief 装配动态页面 + 集中建立全部跨域信号连接（本类的"接线板"）
 *
 * 执行内容：注册跨线程元类型 → 顶部导航改文本 →
 * 动态插页（0=登录门、1=看板、2=报警列表，末尾追加智能识别页）→
 * 报警 toast/角标/面板节流 → AlarmManager / WsClient / FenceManager / AlarmUplink /
 * PadWsServer 的连接与服务启动 → 首次刷角标。
 *
 * 时序与线程要点：
 *   - 必须在 initForm()（已 load 配置）之后调用：导航文本、看板与报警列表都要读配置；
 *   - 页面切换一律按**控件指针**（setCurrentWidget），插页导致索引漂移也不怕；
 *   - AlarmManager::alarmGenerated 由解码线程发出，lambda 经队列连接回到 GUI 线程执行；
 *   - 报警面板节流的 lambda 引用 alarmRefreshTimer_，其创建与 connect 在同一次调用内；
 *   - btnExit 只改文本，分派按对象身份进行（见 buttonClick）。
 *
 * 副作用：启动 WsClient、按需启动内嵌 HTTP 文件服务与 Pad 服务端。
 */
void frmMain::initNewPages()
{
    // 跨线程队列连接需要注册元类型
    qRegisterMetaType<object_detect_result_list>("object_detect_result_list");
    qRegisterMetaType<AlarmRecord>("AlarmRecord");

    // ===== 顶部导航：视频监控 / 报警数据 / 调试设置 / 退出 =====
    // （数据看板暂从 UI 移除，页面与刷新逻辑保留；人员点名、设备盘点、智能识别
    //  三项在下方及 initBusinessPages() 补齐）
    // 只设置文本；图标由 initForm() 统一清空。
    ui->btnMain->setText("视频监控");
    ui->btnRoll->setText("数据看板");
    ui->btnRoll->hide();   // 数据看板暂不上界面（DashboardWidget 及其逻辑保留）
    ui->btnEquipCheck->setText("报警数据");
    ui->btnHelp->setText("调试设置");
    // 退出登录只回到扫码页并停流；程序级退出在登录页「退出程序」。
    // buttonClick 按对象身份分派这颗按钮。
    ui->btnExit->setText("退出登录");
    // 与页面切换钮做视觉分隔：竖线在「退出登录」左侧（.ui 不手改，运行时插入布局）。
    if (QHBoxLayout *topLayout = qobject_cast<QHBoxLayout *>(ui->widgetTop->layout())) {
        const int exitIdx = topLayout->indexOf(ui->btnExit);
        if (exitIdx > 0) {
            auto *divider = new QLabel(QStringLiteral("|"), ui->widgetTop);
            divider->setObjectName(QStringLiteral("navDivider"));
            divider->setAlignment(Qt::AlignCenter);
            divider->setStyleSheet(QString("color:%1; font-size:%2px; padding:0 6px;")
                                       .arg(theme::color(theme::BORDER))
                                       .arg(theme::FS_NAV_TOUCH));
            topLayout->insertWidget(exitIdx, divider);
        }
    }
    // btnData 作为「电子围栏」导航项，btnConfig 隐藏。
    // btnSmart 的标签由 .ui 提供。
    ui->btnData->setText("电子围栏");
    ui->btnData->show();
    if (auto *nav = qobject_cast<QHBoxLayout *>(ui->widgetTop->layout())) {
        nav->removeWidget(ui->btnData);
        nav->insertWidget(nav->indexOf(ui->btnMain) + 1, ui->btnData);
        nav->setSpacing(8);
    }
    ui->labTitle->hide();
    ui->pageMonitor->layout()->setContentsMargins(0, 0, 0, 0);
    ui->pageMonitor->layout()->setSpacing(4);
    ui->btnConfig->hide();

    // 向 stackedWidget 添加数据看板和报警记录页面
    dashboardWidget_ = new DashboardWidget();
    alarmListWidget_ = new AlarmListWidget();

    // 插入到 pageMonitor(视频监控) 之后：index 1=数据看板, 2=报警数据
    ui->stackedWidget->insertWidget(1, dashboardWidget_);
    ui->stackedWidget->insertWidget(2, alarmListWidget_);

    // 栈容器与各页面统一铺不透明底，避免 Qt 只重绘脏区时露出上一帧像素。
    // 切页时同步 repaint 取干净首帧，再延时 update 兜底。
    const auto opaqueBase = [](QWidget *w) {
        w->setAutoFillBackground(true);
        QPalette pal = w->palette();
        pal.setColor(QPalette::Window, QColor(theme::color(theme::BG)));
        w->setPalette(pal);
    };
    opaqueBase(ui->stackedWidget);
    opaqueBase(ui->pageMonitor);
    opaqueBase(ui->pageSettings);
    opaqueBase(ui->widgetLeftMain);
    opaqueBase(ui->widgetRightMain);

    connect(ui->stackedWidget, &QStackedWidget::currentChanged, this, [this](int) {
        // 立即把新页面同步刷上屏（干净首帧）。重活（报警面板/围栏刷新）已由 buttonClick
        // 用 singleShot(0) 排在首帧之后；范围取整窗是因为标题栏与栈平级，切页不标脏它。
        repaint();
        // 一次异步兜底：锚点若在极端时序下尚未出首帧，再标一次全窗脏，确保残像区也被刷到。
        QTimer::singleShot(160, this, [this] { update(); });
    });

    // 电子围栏管理页：尾追加（切页按控件指针，不依赖索引）。背景帧从视频页
    // 对应通道的解码器抓（复用，不另开一路流），以回调注入——页面不握视频页指针。
    fenceManageWidget_ = new FenceManageWidget();
    fenceManageWidget_->setFrameGrabber([this](int ch) -> QImage {
        if (!videoWindow)
            return {};
        PlayerWidget *pw = videoWindow->playerWidget(ch);
        if (!pw || !pw->decoder())
            return {};
        return captureFrameAsImage(pw->decoder());
    });
    // HTTP apply 路由的生效画面也要带真实帧：biz 域不握视频页指针，
    // 经渲染器的帧提供者回调注入（路由跑在 GUI 线程，取帧路径与上面同源）。
    geofence::setFrameProvider([this](const QString &cameraId) -> QImage {
        if (!videoWindow || !cameraId.startsWith(QStringLiteral("CH")))
            return {};
        const int ch = cameraId.mid(2).toInt() - 1;   // "CH1" → 0
        if (ch < 0 || ch >= 4)
            return {};
        PlayerWidget *pw = videoWindow->playerWidget(ch);
        if (!pw || !pw->decoder())
            return {};
        return captureFrameAsImage(pw->decoder());
    });
    // 必须带类型选择器：无选择器的 background 会沿对象树压住所有子控件，
    // 且祖先样式表优先级高于应用级 QSS——工具钮的 :checked 强调色会被它盖掉。
    fenceManageWidget_->setStyleSheet(QString("FenceManageWidget{background:%1;}").arg(theme::color(theme::BG)));
    ui->stackedWidget->addWidget(fenceManageWidget_);

    // ===== 扫码登录页：stackedWidget 的第 0 页（门）=====
    // 页面通过代码插入，切换按控件指针进行，不受索引变化影响。
    login_ = new LoginWidget();
    // 背景与卡片样式由 LoginWidget 自行管理，此处不覆盖样式表。
    ui->stackedWidget->insertWidget(0, login_);
    connect(login_, &LoginWidget::loginSucceeded, this, [this]() {
        onLoginSucceeded();
        pad::PadWsServer::instance().announceLogin(QStringLiteral("EDGE"));
    });
    connect(&pad::PadWsServer::instance(), &pad::PadWsServer::padLoggedIn,
            this, &frmMain::onLoginSucceeded);
    auto &workflow = pad::PadWsServer::instance();
    workflow.stageAllowed = [this](const QString &task, const QString &stage) {
        return rollCallService_ && rollCallService_->getDatabase() &&
            rollCallService_->getDatabase()->allowsStage(task.toStdString(), stage.toStdString());
    };
    connect(&workflow, &pad::PadWsServer::stageChanged, this, [this](const QString &stage) {
        if (stage == "MONITORING") startAllStreams();
        else stopAllStreams();
    });
    auto *stageButton = new QPushButton(tr("作业阶段"), ui->widgetTitle);
    ui->widgetTitle->layout()->addWidget(stageButton);
    connect(stageButton, &QPushButton::clicked, this, [this] {
        const QStringList stages{"PRE_WORK", "MONITORING", "POST_WORK", "CHECKOUT"};
        const QStringList labels{tr("工前清点"), tr("作业监护"), tr("工后清点"), tr("销点核对")};
        const int index = labels.indexOf(QInputDialog::getItem(this, tr("作业阶段"), tr("切换到"), labels, 0, false));
        if (index >= 0 && !pad::PadWsServer::instance().changeStage(
                session::ConstructionSession::instance().snapshot().taskId, stages[index], "EDGE"))
            QMessageBox::information(this, tr("作业阶段"), tr("当前清点记录不满足阶段切换条件"));
    });
    connect(login_, &LoginWidget::loginFailed, this, [this](const QString &reason) {
        appendLog(QString::fromUtf8("登录失败：%1").arg(reason));
    });
    // 「退出程序」→ systemExit：大按钮二次确认后关窗退出（登录前唯一的程序出口）。
    connect(login_, &LoginWidget::exitProgramRequested, this, &frmMain::systemExit);

    // 设置背景
    dashboardWidget_->setStyleSheet(QString("DashboardWidget{background:%1;}").arg(theme::color(theme::BG)));
    alarmListWidget_->setStyleSheet(QString("AlarmListWidget{background:%1;}").arg(theme::color(theme::BG)));

    // ===== 视频监控页面右侧报警列表 =====
    if (ui->widgetRightMain) {
        videoAlarmWidget_ = new VideoAlarmWidget(ui->widgetRightMain);
        QVBoxLayout *rightLayout = new QVBoxLayout(ui->widgetRightMain);
        rightLayout->setContentsMargins(0, 0, 0, 0);
        rightLayout->addWidget(videoAlarmWidget_);

        // 连接报警更新信号
        connect(videoAlarmWidget_, &VideoAlarmWidget::alarmUpdated, this, [this]() {
            alarmListWidget_->refreshTable();
            updateAlarmBadge();
        });

        // 报警面板按 400ms 窗口合并刷新，避免高频报警阻塞 GUI 线程。
        connect(&AlarmManager::instance(), &AlarmManager::alarmGenerated,
                this, [this](const AlarmRecord &) {
                    if (videoAlarmWidget_ && ui->stackedWidget->currentWidget() == ui->pageMonitor) {
                        if (!alarmRefreshTimer_->isActive())
                            alarmRefreshTimer_->start();
                    }
                });

        // 面板只显示 pending 状态的报警。
        // 这类变更由人工操作触发、频率低，直接刷一次，不必再走 400ms 节流。
        connect(&AlarmManager::instance(), &AlarmManager::alarmStatusChanged,
                this, [this](const AlarmRecord &) {
                    if (videoAlarmWidget_ && ui->stackedWidget->currentWidget() == ui->pageMonitor)
                        videoAlarmWidget_->refreshAlarms();
                });
    }

    // ===== 悬浮报警提示 toast =====
    alarmToast_ = new QLabel(this);
    alarmToast_->setStyleSheet(
        QString("QLabel { background: rgba(220,50,50,0.92); color: white;"
                " border-radius: 6px; padding: 10px 16px; font-size: %1px; font-weight: bold; }")
            .arg(theme::FS_BODY));
    alarmToast_->setVisible(false);
    alarmToast_->setWordWrap(true);
    alarmToast_->adjustSize();
    toastTimer_ = new QTimer(this);
    toastTimer_->setSingleShot(true);
    connect(toastTimer_, &QTimer::timeout, alarmToast_, &QLabel::hide);

    // 报警面板节流定时器：单次触发 400ms。窗口内首个报警启动它，期间再来的
    // 报警被忽略（timer 已 active），到期只重建一次面板 → 最多 2.5 次/秒，
    alarmRefreshTimer_ = new QTimer(this);
    alarmRefreshTimer_->setSingleShot(true);
    alarmRefreshTimer_->setInterval(400);
    connect(alarmRefreshTimer_, &QTimer::timeout, this, [this]() {
        if (videoAlarmWidget_) videoAlarmWidget_->refreshAlarms();
    });

    // ===== 未确认报警角标 =====
    // 导航钮去掉图标后文字矩形上移，角标必须跟着重算，否则数字压字。
    // 尺寸从 15/12px 抬到 24/13px：触屏上这枚徽标也顺带要看得清。
    alarmBadge_ = new QLabel(ui->btnEquipCheck);
    alarmBadge_->setStyleSheet(
        QString("QLabel { background: %1; color: white; border-radius: 12px;"
                " font-size: %2px; font-weight: bold; min-width: 24px; max-width: 48px;"
                " padding: 3px 6px; }")
            .arg(theme::color(theme::DANGER))
            .arg(theme::FS_HINT));
    alarmBadge_->setAlignment(Qt::AlignCenter);
    alarmBadge_->setVisible(false);
    alarmBadge_->raise();

    // 连接所有 4 路解码器的检测结果信号到 AlarmManager
    for (int ch = 0; ch < 4; ch++) {
        PlayerWidget *pw = videoWindow->playerWidget(ch);
        if (pw && pw->decoder()) {
            connect(pw->decoder(), &FFmpegVideoDecoder::statusChanged,
                    this, [this](int ch, int online) {
                        AlarmManager::instance().setChannelOnline(ch, online != 0);
                    });
        }
    }

    // 报警信号 -> 悬浮提示 / 角标刷新
    connect(&AlarmManager::instance(), &AlarmManager::alarmGenerated,
            this, &frmMain::showAlarmToast);
    connect(&AlarmManager::instance(), &AlarmManager::statsUpdated,
            this, &frmMain::updateAlarmBadge);

    // 围栏日志信号 -> 调试页面日志
    connect(&geofence::FenceManager::instance(), &geofence::FenceManager::logMessage,
            this, [this](const QString &cat, const QString &msg) {
                log(cat, msg);
            });

    // WebSocket 客户端
    connect(&WsClient::instance(), &WsClient::logMessage,
            this, [this](const QString &cat, const QString &msg) {
                log(cat, msg);
            });
    connect(&WsClient::instance(), &WsClient::alarmReceived,
            this, &frmMain::onWsAlarmReceived);
    connect(&WsClient::instance(), &WsClient::connected,
            this, [this]() { log("system", "WebSocket 已连接到 Aibox"); });
    WsClient::instance().start();

    // 报警上行（P0-1）：本机生成的报警两段式发往对端，出厂默认关闭
    connect(&AlarmUplink::instance(), &AlarmUplink::logMessage,
            this, [this](const QString &cat, const QString &msg) {
                log(cat, msg);
            });

    // url 模式下由装配层启动本机媒体文件服务，并把下载地址注入 AlarmUplink。
    // 该服务为进程级单例，生命周期覆盖整个进程。
    ConfigManager &uplinkCfg = ConfigManager::instance();
    if (uplinkCfg.alarmUplinkEnabled()
        && uplinkCfg.alarmUplinkMediaTransport() == QLatin1String(uplink::kTransportUrl)) {
        HttpFileService &svc = HttpFileService::instance();
        // alarmsDir() 是随 cwd 变的相对路径，服务要的是绝对路径：给错了症状是
        // "URL 全 404，但本地文件明明在"（它退回库默认的 <exe 目录>/www 当根）
        const QString root = QFileInfo(RuntimePaths::alarmsDir()).absoluteFilePath();
        const quint16 port = static_cast<quint16>(uplinkCfg.alarmUplinkMediaHttpPort());
        if (!svc.start(root, port)) {
            log("warning", QStringLiteral("报警媒体文件服务没起来 port=%1，"
                                          "本次不申报媒体地址").arg(port));
        }
        // 地址前缀优先取配置值，可指向反向代理。
        AlarmUplink::instance().setMediaBaseUrl(svc.baseUrl(uplinkCfg.alarmUplinkMediaBaseUrl()));
    }

    AlarmUplink::instance().attach();

    // Pad 入站 WS 服务端默认开启，局域网内可接收报警，握手 Origin 白名单是唯一的访问控制。
    // 日志连接放在 enabled 判断之外，保证设置页中途开启的服务也有日志输出。
    connect(&pad::PadWsServer::instance(), &pad::PadWsServer::logMessage,
            this, [this](const QString &cat, const QString &msg) {
                log(cat, msg);
            });
    // HTTP 面日志走同一出口（category 固定 "pad-http"），连接同样放在 enabled 判断之外。
    connect(&pad::PadHttpServer::instance(), &pad::PadHttpServer::logMessage,
            this, [this](const QString &cat, const QString &msg) {
                log(cat, msg);
            });
    if (uplinkCfg.padServerEnabled()) {
        QString padErr;
        if (!startPadServerFromConfig(&padErr)) {
            log("warning", QStringLiteral("Pad 服务端没起来：%1").arg(padErr));
        } else {
            log("system", QStringLiteral("Pad 服务端已监听 ws://0.0.0.0:%1%2（明文零鉴权，"
                                         "局域网内任何设备都能连进来收报警）")
                              .arg(uplinkCfg.padServerPort()).arg(uplinkCfg.padServerPath()));
        }
    }

    // Pad 接口 v1 的 HTTP `/api/` 面（§4~§7）。与上面那台 WS 是**两个口、两台服务端**：
    // 那台只推报警，这台能被写——处置/误报/已读/围栏增删改全从这里进。
    // 默认开着（pad_http.enabled 出厂 true），关掉是彻底不 bind。
    if (uplinkCfg.padHttpEnabled()) {
        QString httpErr;
        if (!startPadHttpFromConfig(&httpErr)) {
            log("warning", QStringLiteral("Pad HTTP 面没起来：%1").arg(httpErr));
        } else {
            log("system", QStringLiteral("Pad HTTP 面已监听 http://0.0.0.0:%1/api/（明文零鉴权，"
                                         "局域网内任何设备都能改报警状态与围栏；关闭请写 "
                                         "pad_http.enabled=false）")
                              .arg(uplinkCfg.padHttpPort()));
            if (!uplinkCfg.padHttpExposeStreamCredentials()) {
                // 只在默认那档提一次：现场看不到"为什么 Pad 播不起来"的时候，这一句是唯一线索
                log("info", QStringLiteral("发给 Pad 的 liveUrl 已剥掉视频源口令"
                                          "（要保留请打开 pad_http.expose_stream_credentials）"));
            }
        }
    }

    // Pad RTSP 直播（带检测框画面）：本机把画好框的码流经 ZLM 分发，
    // §6.1 的 liveUrl 优先指到这里。默认开（pad_rtsp.enabled 出厂 true）。
    // 与 HttpFileService 共享 mk_env_init1（zlm_env），谁先起谁初始化运行时。
    if (uplinkCfg.padRtspEnabled()) {
        const quint16 rtspPort = static_cast<quint16>(uplinkCfg.padRtspPort());
        if (!RtspLiveService::instance().start(rtspPort)) {
            log("warning", QStringLiteral("Pad RTSP 直播没起来 port=%1，"
                                          "发给 Pad 的 liveUrl 将回落到原始视频源地址").arg(rtspPort));
        } else {
            log("system", QStringLiteral("Pad RTSP 直播已监听 rtsp://0.0.0.0:%1/live/<CHx>"
                                         "（带检测框画面；关闭请写 pad_rtsp.enabled=false）")
                              .arg(rtspPort));
        }
    }

    // 类别名表由解码器按通道槽位建立（见 FFmpegVideoDecoder::buildCascadeTasks）。

    updateAlarmBadge();
}

/**
 * @brief 按当前配置起 Pad WS 服务端（连同它出证据用的 8090 文件服务）
 * @param err 失败原因（中文），可为空
 * @return true = 已在监听
 *
 * 只负责启动。调用方需先调用 PadWsServer::stop()：start() 在已监听时返回 true，
 * 不会更换端口。证据服务为进程级单例，仅在未运行时补起且从不停用；
 * 配置提供了 media_base_url 时直接使用该地址。
 */
bool frmMain::startPadServerFromConfig(QString *err)
{
    ConfigManager &cfg = ConfigManager::instance();
    pad::ServerConfig padCfg;
    padCfg.port = static_cast<quint16>(cfg.padServerPort());
    padCfg.path = cfg.padServerPath();
    padCfg.deviceId = cfg.padServerDeviceId();
    padCfg.syncLimit = cfg.padServerSyncLimit();

    const QString mediaOverride = cfg.padServerMediaBaseUrl();
    HttpFileService &media = HttpFileService::instance();
    const QString mediaRoot = QFileInfo(RuntimePaths::alarmsDir()).absoluteFilePath();
    if (mediaOverride.isEmpty() && !media.running()) {
        const quint16 mediaPort = static_cast<quint16>(cfg.alarmUplinkMediaHttpPort());
        if (!media.start(mediaRoot, mediaPort)) {
            log("warning", QStringLiteral("Pad 服务端要出证据地址，但媒体文件服务 port=%1 没起来"
                                          "——本次报警只发文字").arg(mediaPort));
        }
    }
    padCfg.mediaRootDir = mediaRoot;
    padCfg.mediaBaseUrl = media.baseUrl(mediaOverride);

    return pad::PadWsServer::instance().start(padCfg, err);
}

/**
 * @brief 按当前配置起 Pad HTTP `/api/` 服务端（v1 §4 处置 / §5 围栏 / §6 视频 / §7 设备）
 * @param err 失败原因（中文），可为空
 * @return true = 已在监听
 *
 * 路由在本函数中安装（registerPadHttpRoutes 先 clearRoutes 再逐条 addRoute），
 * ctx 按值传入 handler，配置变更后需重新调用本函数。
 * 围栏画面与整改照片由 8090 媒体服务提供，该服务仅在未运行时补起、从不停用；
 * 媒体服务不可用时 `/api/` 仍照常监听。
 * deviceId 经 pad::defaultDeviceId() 与 WS 服务端取同一来源。
 * 调用方需先调用 PadHttpServer::stop()：start() 在已监听时返回 true，不更换端口。
 */
bool frmMain::startPadHttpFromConfig(QString *err)
{
    ConfigManager &cfg = ConfigManager::instance();

    pad::HttpServerConfig httpCfg;
    httpCfg.port = static_cast<quint16>(cfg.padHttpPort());
    // 正文上限配置单位为 MB，传入值为字节。
    httpCfg.maxBodyBytes = static_cast<qint64>(cfg.padHttpMaxBodyMb()) * 1024LL * 1024LL;
    httpCfg.deviceId = cfg.padServerDeviceId().isEmpty()
        ? pad::defaultDeviceId()
        : cfg.padServerDeviceId();

    pad::HttpApiContext ctx;
    ctx.countDbPath = RuntimePaths::rollCallDb(QString::fromStdString(workspace_));
    ctx.countReady = [this](bool person) {
        return rollCallService_ && rollCallService_->isReady() &&
            (person || (equipmentService_ && equipmentService_->isReady()));
    };
    ctx.processCount = [this](const QJsonObject &meta,const QStringList &photos,int baseline) {
        if (session::ConstructionSession::instance().snapshot().taskId != meta.value("taskId").toString())
            return false;
        const bool person = meta.value("type") == "PERSON";
        const bool after = meta.value("phase") == "AFTER";
        auto *db = rollCallService_->getDatabase();
        std::vector<std::string> files;
        for (const auto &file : photos) files.push_back(file.toStdString());
        const auto metadata = QJsonDocument(meta).toJson(QJsonDocument::Compact).toStdString();
        const auto name = ("Pad-" + QUuid::createUuid().toString(QUuid::WithoutBraces)).toStdString();
        int task = baseline;
        if (!after) task = person ? rollCallService_->createRegistrationTask(name) : equipmentService_->createEquipmentTask(name);
        if (task <= 0) return false;
        bool saved = false;
        if (!person) {
            const auto result = equipmentService_->processPhotos(task, files, after ? 1 : 0);
            saved = result.success && db->savePadCount(metadata,[&]{return equipmentService_->saveResult(result);});
        } else if (!after) {
            const auto result = rollCallService_->processPhotos(task,files);
            saved = result.photos.size()==files.size() && db->savePadCount(metadata,[&]{return rollCallService_->saveTaskResult(result);});
        } else {
            const auto result = rollCallService_->matchCancellation(task,files);
            int matched = 0;
            for (const auto &match : result.matches) if (match.status==1) ++matched;
            saved = result.photos.size()==files.size() && db->savePadCount(metadata,[&]{
                return rollCallService_->confirmCancellation(task,matched,result,true);
            });
        }
        if (!saved && !after) rollCallService_->deleteTask(task);
        return saved;
    };
    ctx.deviceId = httpCfg.deviceId;
    ctx.exposeStreamCredentials = cfg.padHttpExposeStreamCredentials();
    // 通道在线状态统一取 AlarmManager 的记录。
    ctx.channelOnline = [](int channel) {
        return AlarmManager::instance().isChannelOnline(channel);
    };
    ctx.fenceFrameDir = cfg.padHttpFenceFrames() ? QStringLiteral("fence-frames") : QString();

    const QString mediaOverride = cfg.padServerMediaBaseUrl();
    HttpFileService &media = HttpFileService::instance();
    const QString mediaRoot = QFileInfo(RuntimePaths::alarmsDir()).absoluteFilePath();
    if (mediaOverride.isEmpty() && !media.running()) {
        const quint16 mediaPort = static_cast<quint16>(cfg.alarmUplinkMediaHttpPort());
        if (!media.start(mediaRoot, mediaPort)) {
            log("warning", QStringLiteral("Pad HTTP 面要出围栏画面/整改照片地址，但媒体文件服务"
                                          " port=%1 没起来——apply 会回 503/3003，处置照片不给地址")
                               .arg(mediaPort));
        }
    }
    ctx.mediaRootDir = mediaRoot;
    ctx.mediaBaseUrl = media.baseUrl(mediaOverride);

    pad::PadHttpServer &server = pad::PadHttpServer::instance();
    pad::registerPadHttpRoutes(&server, ctx);
    return server.start(httpCfg, err);
}
