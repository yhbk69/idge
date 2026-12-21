/**
 * @file frmmain.cpp
 * @brief 主窗口生命周期、样式、导航与窗口控制的装配。
 */

#include "frmmain.h"
#include "compose_anchor_widget.h"
#include "main_window_log.h"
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
// 构造 / 析构
// ==========================================

/**
 * @brief 构造主窗（顺序约束见 frmmain.h 的 @brief）
 *
 * 五个 init* 调用之间的依赖：initForm 第 9 步才 load 配置，后面每一步都在读它；
 * initNewPages 里两处按**索引** insertWidget(1/2) 插看板与报警列表，initBusinessPages
 * 智能识别页尾追加，切页按控件指针进行。
 * enableTouchScrollAll 与 showLoginGate 必须排在最末：前者只扫"此刻已存在"的子件，
 * 后者要求所有页面都已建好才盖得住。
 * 四路视频不在构造里开：原第 11 步已挪到 onLoginSucceeded() → startAllStreams()。
 */
frmMain::frmMain(Gb28181Manager *gb28181, QWidget *parent)
    : QWidget(parent), ui(new Ui::frmMain), gb28181_(gb28181)
{
    ui->setupUi(this);
    logPanel_.reset(new MainWindowLog(ui->textBrowserLog));
    this->initForm();
    this->initStyle();
    this->initNewPages();
    this->initBusinessPages();
    this->initLeftMain();
    // 触屏拖动滚动挂到本页所有可滚动区。必须晚于**所有**页面构建：
    // findChildren 扫的是"此刻已存在"的子件，而 initForm() 之后还有
    // initNewPages/initBusinessPages/initLeftMain 在造件 —— 放 initForm 末尾会漏掉大半。
    // 按需 new 的对话框（通道模型选择框、智能识别）不在这里，各自在创建处补一行。
    //
    QtHelper::enableTouchScrollAll(this);

    // 触屏命中区审计：IDGE_TOUCHDUMP=1 时每 2s 打一遍**当前可见**的可点件真实高度。
    // 为什么必须实测而不能推算：min-height 不含 padding/border、setFixedSize 会封顶、
    // 内联 QSS 会打穿皮肤层，三条规则叠加后代码里的数字和屏幕上的像素经常不符。
    // 不开这个变量时零开销（定时器都不建）。
    if (qEnvironmentVariableIsSet("IDGE_TOUCHDUMP")) {
        QTimer *dumpTimer = new QTimer(this);
        dumpTimer->setInterval(2000);
        connect(dumpTimer, &QTimer::timeout, this, [this]() {
            QtHelper::dumpTouchGeometry(this);
        });
        dumpTimer->start();
    }

    // IDGE_TEXTDUMP=1 时每 2s 输出可见控件的所需/可用宽度。
    if (qEnvironmentVariableIsSet("IDGE_TEXTDUMP")) {
        QTimer *textTimer = new QTimer(this);
        textTimer->setInterval(2000);
        connect(textTimer, &QTimer::timeout, this, [this]() {
            QtHelper::dumpTextTruncation(this);
        });
        textTimer->start();
    }

    // 所有页面建好后合上门，登录页是构造完成后唯一可见的页面。
    // 四路视频尚未开启，登录期间不推流、不检测、不出报警。
    showLoginGate();
}

/**
 * @brief 析构只做 delete ui（停流已在 closeEvent 完成，见 frmmain.h 的说明）
 *
 * delete ui 会连带拆掉对象树里的业务页与两个宿主 QDialog；如果那时还有模态识别框
 * 在跑，它的析构里 quit()+wait() 会等 NPU 收尾（那类对话框都是 exec() 模态，
 * 正常流程走不到这里，所以不必在这里额外做停线程处理）。
 * 成员里的 shared_ptr 服务在本函数返回后才析构，顺序上晚于所有页面 —— 页面析构
 * 期间服务仍然存活，这是它们敢于在析构里回调服务的原因。
 */
frmMain::~frmMain()
{
    delete ui;
}

// ==========================================
// QSS 颜色提取工具函数
// ==========================================

/**
 * @brief 从 QSS 样式表中提取单个颜色值
 * @param qss   完整的 QSS 样式表字符串
 * @param flag  颜色标记（如 "TextColor:"）
 * @param color [out] 提取到的颜色值
 *
 * 只认 **7 个字符的 #RRGGBB**（mid 的长度写死 7）：皮肤层里所有标记都按这个格式写。
 * 遇到 rgba(...)、#RRGGBBAA 或 6 位不带 # 的写法会截出错的串而**不报错**；
 * 找不到 flag 时 color 保持调用方传进来的原值（不清空），所以调用前要自己给默认色。
 */
void frmMain::getQssColor(const QString &qss, const QString &flag, QString &color)
{
    int index = qss.indexOf(flag);
    if (index >= 0) {
        color = qss.mid(index + flag.length(), 7);
    }
}

/**
 * @brief 从 QSS 样式表中提取所有主题颜色
 * 包括：文字色、面板色、边框色、正常渐变色、深色渐变色、高亮色
 */
void frmMain::getQssColor(const QString &qss, QString &textColor, QString &panelColor,
                          QString &borderColor, QString &normalColorStart, QString &normalColorEnd,
                          QString &darkColorStart, QString &darkColorEnd, QString &highColor)
{
    getQssColor(qss, "TextColor:", textColor);
    getQssColor(qss, "PanelColor:", panelColor);
    getQssColor(qss, "BorderColor:", borderColor);
    getQssColor(qss, "NormalColorStart:", normalColorStart);
    getQssColor(qss, "NormalColorEnd:", normalColorEnd);
    getQssColor(qss, "DarkColorStart:", darkColorStart);
    getQssColor(qss, "DarkColorEnd:", darkColorEnd);
    getQssColor(qss, "HighColor:", highColor);
}

// ==========================================
// 窗体初始化
// ==========================================

/**
 * @brief 初始化窗体基础属性
 *
 * 执行顺序：
 *   1. 设置无边框窗体
 *   2. 设置标题栏图标（FontAwesome）
 *   3. 设置标题文字
 *   4. 配置顶部导航按钮
 *   5. 初始化左侧导航
 *   6. 加载 config.json 并初始化调试页面
 */
void frmMain::initForm()
{
    // 0. 合成锚点：1×1 透明 QOpenGLWidget 常驻可见，保持 GL 合成上屏路径。
    //    必须早于一切 GL 页面装配。
    composeAnchor_ = new ComposeAnchorWidget(this);
    composeAnchor_->show();

    // 1. 设置无边框窗体
    QtHelper::setFramelessForm(this);

    // 2. 标题栏图标
    IconHelper::setIcon(ui->btnMenu_Min, 0xf068);
    IconHelper::setIcon(ui->btnMenu_Max, 0xf067);
    IconHelper::setIcon(ui->btnMenu_Close, 0xf00d);
    // 窗口控制按钮整块隐藏，退出走登录页「退出程序」与顶部导航「退出登录」。
    // 隐藏的是 widgetMenu 子件，标题栏恢复显示时它不会重新出现。
    ui->widgetMenu->hide();
    // 隐藏标题左侧的日历图标。
    ui->labIco->hide();

    // 3. 标题栏属性
    ui->widgetTitle->setProperty("form", "title");
    // 窗口拖动由 QtHelper::setFramelessForm 处理。
    ui->widgetTop->setProperty("nav", "top");

    // 4. 设置标题文字
    QFont font;
    font.setPixelSize(30);
    font.setBold(true);
    ui->labTitle->setFont(font);
    ui->labTitle->setText("施工行为监测与分析");
    this->setWindowTitle(ui->labTitle->text());

    // 5. stackedWidget 全局样式（统一基础字号，页面内可再覆盖）
    ui->stackedWidget->setStyleSheet(QString("QLabel{font-size:%1px;}").arg(theme::FS_BODY));

    // 6. 配置顶部导航按钮：纯文字，字号 FS_NAV_TOUCH，最小宽度 160px。
    // 竖向 padding 由 blacksoft.css 的 QWidget[nav="top"] QAbstractButton 提供。
    QList<QAbstractButton *> tbtns = ui->widgetTop->findChildren<QAbstractButton *>();
    foreach (QAbstractButton *btn, tbtns) {
        QToolButton *tbtn = qobject_cast<QToolButton *>(btn);
        btn->setIcon(QIcon());
        btn->setMinimumWidth(160);
        btn->setCheckable(true);
        if (tbtn) {
            tbtn->setToolButtonStyle(Qt::ToolButtonTextOnly);
            tbtn->setMinimumHeight(theme::TOUCH_MAIN_H);
            QFont bf = tbtn->font();
            bf.setPixelSize(theme::FS_NAV_TOUCH);
            tbtn->setFont(bf);
        }
        connect(btn, SIGNAL(clicked()), this, SLOT(buttonClick()));
    }

    // 三钮区已隐藏，宽度让给导航与登录人角标。
    ui->widgetMenu->setMinimumWidth(0);
    ui->widgetMenu->setMaximumWidth(0);

    // 6.5 登录人角标：插在 spacer 与三钮区之间，未登录时隐藏。
    //     它是 widgetTitle 的直接子件，不参与 widgetTop 的导航批量设置与文字分派。
    // 登录人角标：app-main 顶栏同款 tonal 胶囊（hover 底 + accent 字）。
    sessionBadge_ = new QPushButton(ui->widgetTitle);
    sessionBadge_->setCursor(Qt::PointingHandCursor);
    sessionBadge_->setMinimumHeight(theme::TOUCH_MAIN_H);
    sessionBadge_->setMaximumHeight(theme::TOUCH_MAIN_H);
    sessionBadge_->setStyleSheet(
        QString("QPushButton { color:%1; background:%2; border:none;"
                "border-radius:%3px; padding:0 20px; font-size:%4px; }"
                "QPushButton:hover { background:%5; }"
                "QPushButton:pressed { background:%6; }")
            .arg(theme::color(theme::ACCENT), theme::color(theme::HOVER))
            .arg(theme::TOUCH_MAIN_H / 2)
            .arg(theme::FS_NAV_TOUCH)
            .arg(theme::color(theme::ALT), theme::color(theme::FIELD)));
    connect(sessionBadge_, &QPushButton::clicked, this, &frmMain::openSessionDetail);
    sessionBadge_->hide();
    // 插在最后一项之前，即三钮区 widgetMenu 前方。
    ui->horizontalLayout_2->insertWidget(ui->horizontalLayout_2->count() - 1, sessionBadge_);

    // 默认选中"视频监控"
    ui->btnMain->click();

    // 7. 左侧导航按钮样式
    ui->widgetLeftMain->setProperty("flag", "left");
    ui->pageMonitor->setStyleSheet(QString("QWidget[flag=\"left\"] QAbstractButton{min-height:%1px;max-height:%1px;}").arg(60));

    // 8. 获取视频监控窗口指针（用于后续打开视频）
    videoWindow = ui->lab1;
    if (videoWindow) videoWindow->setGb28181(gb28181_);

    // 9. 加载配置文件
    ConfigManager::instance().load(RuntimePaths::configFile());

    // 9.5 装入扫码登录校验口径：只比对本机当前计划。
    //     该步骤位于登录页创建之前，保证第一张码也按此口径校验。
    {
        session::LoginPolicy policy;
        policy.expectedTaskId = ConfigManager::instance().qrLoginExpectedTaskId();
        session::ConstructionSession::instance().setLoginPolicy(policy);
    }

    // 10. 加载围栏配置并设置各通道覆盖层的通道号。
    //     setChannel() 内部立即调用 loadFences() 读取 FenceManager 的内存表，
    //     因此先 loadFromConfig() 再 setChannel()，否则画布拿到的围栏表为空。
    geofence::FenceManager::instance().loadFromConfig();
    for (int i = 0; i < 4; ++i) {
        PlayerWidget *pw = videoWindow->playerWidget(i);
        if (pw) pw->setChannel(i);
    }

    // 11. 四路视频在 onLoginSucceeded() 中经 startAllStreams() 开启（幂等）。
    //     enabled=false 的通道留空。运行期改动由设置页经 applyChannelConfigNow() 生效。

    // 12. 初始化调试帮助页（从 config 读取配置填充 UI）
    initDebugPage();
}

/**
 * @brief 加载 QSS 样式表并提取主题颜色
 * 样式表文件: :/qss/blacksoft.css（黑色主题）
 *
 * qss.mid(20, 7) 取全局调色板底色，getQssColor() 从标记后截取 7 个字符（#RRGGBB）。
 * 两处依赖 blacksoft.css 的头部格式，取色结果供左侧导航样式使用。
 */
void frmMain::initStyle()
{
    QString qss = QtHelper::getStyle(":/qss/blacksoft.css");
    if (!qss.isEmpty()) {
        // 皮肤源文件始终是暗色令牌版，运行期按当前主题归一化（幂等）。
        // 必须在取 paletteColor / getQssColor 之前做，导航栏取色才会跟着换。
        qss = theme::adaptStyleSheet(qss);
        QString paletteColor = qss.mid(20, 7);
        qApp->setPalette(QPalette(QColor(paletteColor)));
        qApp->setStyleSheet(qss);
    }

    // 从样式表中提取主题颜色
    QString textColor, panelColor, borderColor, normalColorStart, normalColorEnd, darkColorStart, darkColorEnd, highColor;
    getQssColor(qss, textColor, panelColor, borderColor, normalColorStart, normalColorEnd, darkColorStart, darkColorEnd, highColor);

    // 保存颜色到成员变量，供左侧导航的 IconHelper::StyleColor 使用。
    // darkTextColor 与 normalTextColor 取同一值。
    this->borderColor = highColor;
    this->normalBgColor = normalColorStart;
    this->darkBgColor = panelColor;
    this->normalTextColor = textColor;
    this->darkTextColor = normalTextColor;
}

// ==========================================
// 导航按钮点击处理
// ==========================================

/**
 * @brief 顶部导航按钮点击处理
 * 页面切换用 setCurrentWidget 按控件指针（避免索引漂移）：
 *   - "视频监控" -> pageMonitor（视频监控页）
 *   - "数据看板" -> dashboardWidget_（数据看板）
 *   - "报警数据" -> alarmListWidget_（报警数据）
 *   - "智能识别" -> smartPage_（二维码 + OCR + 人员点名 + 设备盘点）
 *   - btnExit（"退出登录"）-> onLogoutRequested()，**按对象身份**分派，见下
 * 人员点名/设备盘点不是导航项：它们在智能识别页里以卡片入口 + 弹窗呈现。
 */
void frmMain::buttonClick()
{
    QAbstractButton *b = (QAbstractButton *)sender();

    // 更新按钮选中状态；「退出登录」不对应页面，不参与选中态。
    QList<QAbstractButton *> tbtns = ui->widgetTop->findChildren<QAbstractButton *>();
    foreach (QAbstractButton *btn, tbtns) {
        btn->setChecked(btn == b && btn != ui->btnExit);
    }

    // 「退出登录」按对象身份分派。
    if (b == ui->btnExit) {
        onLogoutRequested();
        return;
    }

    const QString name = b->text();

    // 切换页面
    if (name == "视频监控") {
        ui->stackedWidget->setCurrentWidget(ui->pageMonitor);
        // 先让新页面画出首帧，再重建报警面板：面板全量重建实测 600~765ms，
        // 面板全量重建耗时较长，排在首帧之后执行。
        QTimer::singleShot(0, this, [this] {
            if (videoAlarmWidget_ && ui->stackedWidget->currentWidget() == ui->pageMonitor)
                videoAlarmWidget_->refreshAlarms();
        });
    } else if (name == "数据看板") {
        ui->stackedWidget->setCurrentWidget(dashboardWidget_);
    } else if (name == "报警数据") {
        if (ui->stackedWidget->currentWidget() != alarmListWidget_) {
            alarmListWidget_->setProperty("returnPage", ui->stackedWidget->currentIndex());
            ui->stackedWidget->setCurrentWidget(alarmListWidget_);
        }
    } else if (name == "智能识别") {
        ui->stackedWidget->setCurrentWidget(smartPage_);
    } else if (name == "电子围栏") {
        ui->stackedWidget->setCurrentWidget(fenceManageWidget_);
        // 同理：围栏页要读库并抓帧渲染，放到首帧之后再加载。
        QTimer::singleShot(0, this, [this] {
            if (fenceManageWidget_ && ui->stackedWidget->currentWidget() == fenceManageWidget_)
                fenceManageWidget_->openFromMonitor(videoWindow ? videoWindow->expandedChannel() : -1);
        });
    }
}

// ==========================================
// 左侧导航初始化
// ==========================================

/**
 * @brief 初始化视频监控页左侧导航
 * 图标：相机(0xf030)、图片(0xf03e)、USB(0xf247)
 *
 * 当前 btnsMain 为空，循环不执行，IconHelper::setStyle() 接收空列表。
 */
void frmMain::initLeftMain()
{
    iconsMain << 0xf030 << 0xf03e << 0xf247;

    for (int i = 0; i < btnsMain.count(); ++i) {
        QToolButton *btn = (QToolButton *)btnsMain.at(i);
        btn->setCheckable(true);
        btn->setToolButtonStyle(Qt::ToolButtonTextUnderIcon);
        connect(btn, SIGNAL(clicked(bool)), this, SLOT(leftMainClick()));
    }

    // 配置导航栏样式颜色
    IconHelper::StyleColor styleColor;
    styleColor.position = "left";
    styleColor.iconSize = 18;
    styleColor.iconWidth = 35;
    styleColor.iconHeight = 25;
    styleColor.borderWidth = 4;
    styleColor.borderColor = borderColor;
    styleColor.setColor(normalBgColor, normalTextColor, darkBgColor, darkTextColor);
    IconHelper::setStyle(ui->widgetLeftMain, btnsMain, iconsMain, styleColor);
}

// ==========================================
// 左侧导航点击处理
// ==========================================

/**
 * @brief 左侧导航按钮互斥选中（只改 checked 状态，不切页面）
 * 只更新左侧按钮的选中态，不切换 stackedWidget。
 */
void frmMain::leftMainClick()
{
    QAbstractButton *b = (QAbstractButton *)sender();
    for (int i = 0; i < btnsMain.count(); ++i) {
        QAbstractButton *btn = btnsMain.at(i);
        btn->setChecked(btn == b);
    }
}

// ==========================================
// 窗口控制按钮
// ==========================================

/**
 * @brief 系统最小化
 */
void frmMain::on_btnMenu_Min_clicked()
{
    // 全屏态下先退出全屏再最小化，恢复时回到 restoreGeometry_ 保存的几何。
    if (isFullScreen()) {
        on_btnMenu_Max_clicked();
    }
    showMinimized();
}

// ============================================================================
// on_btnMenu_Max_clicked —— 最大化/还原 = 真全屏的切换
// ============================================================================
// 全屏通过 showFullScreen() 请求 _NET_WM_STATE_FULLSCREEN，由窗口管理器收起 dock。
// restoreGeometry_ 保存退出全屏前的几何，作为成员与窗口实例绑定。
// canMove 属性供 appinit.cpp 的全局事件过滤器判断是否允许标题栏拖动。
// ============================================================================
void frmMain::on_btnMenu_Max_clicked()
{
    if (isFullScreen()) {
        showNormal();
        if (restoreGeometry_.isValid()) {
            setGeometry(restoreGeometry_);
        }
    } else {
        restoreGeometry_ = geometry();
        showFullScreen();
    }
    setProperty("canMove", !isFullScreen());
}

/**
 * @brief 标题栏 × 槽（按钮已隐藏）
 *
 * 三个窗口钮整块隐藏（触屏口径：64px 钮里 glyph 只有 12px，按不准），
 * 用户侧出口是登录页「退出程序」与顶部导航的「退出登录」。
 * 这里保留槽只为兼容 .ui 的按名连接，转调 systemExit 保持口径一致。
 */
void frmMain::on_btnMenu_Close_clicked()
{
    systemExit();
}

/**
 * @brief 系统退出入口：登录页「退出程序」与标题栏关闭钮共用
 *
 * 退出前经 QtHelper::askConfirm 二次确认，默认按钮为取消。
 * 询问框按触发窗口所在屏居中。
 */
void frmMain::systemExit()
{
    if (QtHelper::askConfirm(nullptr, tr("退出系统"), tr("确认要退出系统吗？"), false)
        == QMessageBox::Ok) {
        close();
    }
}

/**
 * @brief 关窗：先停四路，再退事件循环
 *
 * stopAllStreams() 在 qApp->quit() 之前完成，保证 delete ui 拆 PlayerWidget 时
 * 四条解码线程已退出（QThread 仍运行时被销毁会 abort）。
 * 未登录时 streamsRunning_ 为 false，停流为空操作。
 */
void frmMain::closeEvent(QCloseEvent *event)
{
    // 停流序列抽到 stopAllStreams()（与"退出登录"共用同一段，见那边的说明）
    stopAllStreams();
    event->accept();
    qApp->quit();
}

/**
 * @brief .ui 对象名自动连接的空槽，当前无触发路径。
 */
void frmMain::on_pageRoll_customContextMenuRequested(const QPoint &pos)
{
}


void frmMain::log(const QString &category, const QString &message)
{
    logPanel_->append(category, message);
}

void frmMain::appendLog(const QString &msg)
{
    logPanel_->appendPlain(msg);
}
