#pragma execution_character_set("utf-8")

/**
 * @file frmvideowindow.cpp
 * @brief 视频监控窗口 - 4路视频2x2网格显示
 *
 * 功能：
 *   - 4个 PlayerWidget 组成 2x2 网格
 *   - 每个通道独立解码和显示
 *   - 通过 openVideo(int ch, QString path) 从外部加载视频
 *   - 围栏只做显示（PlayerWidget 内的 FenceOverlay），绘制/编辑在「电子围栏」页
 */

#include "frmvideowindow.h"
#include "ui_frmvideowindow.h"
#include "player_widget.h"
#include "runtime_paths.h"
#include "annotated_push_source.h"
#include "gb28181_frame_feed.h"
#include "gb28181_manager.h"
#include "onvif_config.h"
#include "onvif_scan_dialog.h"
#include "onvif_service.h"

#include <QFont>
#include <QHBoxLayout>
#include <QLabel>
#include <QMetaObject>
#include <QPushButton>
#include <QThread>
#include <vector>

// ============================================================================
// 构造函数
// ============================================================================
// 作用：初始化视频监控窗口，创建 UI 布局并调用 initForm 完成信号连接
// ============================================================================
frmVideoWindow::frmVideoWindow(QWidget *parent) : QWidget(parent), ui(new Ui::frmVideoWindow)
{
    ui->setupUi(this);       // 加载 Qt Designer 设计的界面布局
    ui->gridLayout->setContentsMargins(0, 0, 0, 0);  // 去除 gridLayout 默认边距，消除左侧空白
    ui->gridLayout->setSpacing(0);                     // 去除视频窗口之间的间距
    // 显式声明"两列两行等分"，不依赖 QGridLayout 的隐含均分行为。
    ui->gridLayout->setColumnStretch(0, 1);
    ui->gridLayout->setColumnStretch(1, 1);
    ui->gridLayout->setRowStretch(0, 1);
    ui->gridLayout->setRowStretch(1, 1);
    this->initForm();        // 初始化信号连接
}

// ============================================================================
// 析构函数
// ============================================================================
// 作用：手动释放4个视频播放器控件和 UI 对象，防止内存泄漏
//       注意：由于播放器控件是 UI 管理的子对象，需逐个 delete
// ============================================================================
frmVideoWindow::~frmVideoWindow()
{
    for (auto &source : pushSources_) {
        if (source) source->stop();
        source.reset();
    }
    for (auto &feed : feeds_) feed.reset();
    if (onvifThread_) {
        if (onvifService_)
            QMetaObject::invokeMethod(onvifService_, "shutdown", Qt::BlockingQueuedConnection);
        onvifThread_->quit();
        onvifThread_->wait(3000);
    }
    delete ui->videoWindow1;  // 释放通道1的播放器
    delete ui->videoWindow2;  // 释放通道2的播放器
    delete ui->videoWindow3;  // 释放通道3的播放器
    delete ui->videoWindow4;  // 释放通道4的播放器
    delete ui;                // 释放 UI 对象
}

// ============================================================================
// initForm —— 初始化视频窗口
// ============================================================================
// 作用：只做信号连接，不在这里打开视频。
//       视频由 frmMain 在 ConfigManager 加载完成后调用 openVideo() 打开。
// ============================================================================
void frmVideoWindow::initForm()
{
    // 连接4个播放器的按钮点击信号到本窗口的 btnClicked 槽函数
    // 当播放器内部按钮被点击时，会触发此信号链
    connect(ui->videoWindow1, SIGNAL(btnClicked(QString)), this, SLOT(btnClicked(QString)));
    connect(ui->videoWindow2, SIGNAL(btnClicked(QString)), this, SLOT(btnClicked(QString)));
    connect(ui->videoWindow3, SIGNAL(btnClicked(QString)), this, SLOT(btnClicked(QString)));
    connect(ui->videoWindow4, SIGNAL(btnClicked(QString)), this, SLOT(btnClicked(QString)));

    // ONVIF 搜索入口：不改动四路 PlayerWidget 的既有装配，仅在网格下方加一条状态栏。
    auto *bar = new QWidget(this);
    auto *barLayout = new QHBoxLayout(bar);
    barLayout->setContentsMargins(0, 4, 0, 0);
    barLayout->setSpacing(16);
    scanButton_ = new QPushButton(QStringLiteral("开始搜索"), bar);
    sourceLabel_ = new QLabel(QStringLiteral("视频源：配置文件"), bar);
    QFont scanFont = scanButton_->font();
    scanFont.setPixelSize(28);
    scanButton_->setFont(scanFont);
    scanButton_->setStyleSheet(QStringLiteral(
        "QPushButton { padding: 4px 18px; background: #2A2F3A; color: #FFFFFF;"
        " border: 1px solid #4A5262; border-radius: 6px; }"
        "QPushButton:hover { background: #343B48; }"
        "QPushButton:pressed { background: #20252E; }"));
    barLayout->addWidget(scanButton_);
    barLayout->addWidget(sourceLabel_, 1);
    ui->gridLayout->addWidget(bar, 2, 0, 1, 2);
    connect(scanButton_, &QPushButton::clicked, this, &frmVideoWindow::startScanDialog);
}

// ============================================================================
// openVideo —— 打开视频到指定通道
// ============================================================================
// 作用：根据通道号找到对应的播放器控件，并将视频文件路径传递给它进行解码播放
// @param ch   通道号（0-3）
// @param path 视频文件路径
// 两个重载的关系：QString 版是"只有一个地址"的旧写法，包一条全默认的流再转给正式入口。
// 空地址一律不动现有画面 —— 半路清空配置时把 tile 打回"待接入"比黑屏更容易看懂。
// ============================================================================
void frmVideoWindow::openVideo(int ch, const QString &path)
{
    VideoSourceCfg source;
    source.url = path;
    openVideo(ch, source);
}

void frmVideoWindow::openVideo(int ch, const VideoSourceCfg &source)
{
    PlayerWidget *pw = playerWidget(ch);   // 根据通道号获取播放器指针
    if (pw && !source.url.isEmpty()) {     // 确保播放器有效且地址非空
        pw->open(source, ch);              // 地址与打开参数一起交给播放器
    }
}

// ============================================================================
// btnClicked —— 播放器按钮点击事件处理
// ============================================================================
// 作用：当播放器内部按钮被点击时，处理放大/缩小操作
//       通过 sender() 获取触发信号的对象，从而确定是哪个通道的播放器
// ============================================================================
void frmVideoWindow::btnClicked(const QString &objName)
{
    PlayerWidget *videoWindow = (PlayerWidget *)sender();
    
    if (objName == "expand") {
        // 判断当前是否已放大
        if (expandedChannel_ >= 0) {
            // 已放大，恢复四宫格
            setExpandedMode(expandedChannel_, false);
        } else {
            // 未放大，找到该通道号并放大
            int ch = -1;
            if (videoWindow == ui->videoWindow1) ch = 0;
            else if (videoWindow == ui->videoWindow2) ch = 1;
            else if (videoWindow == ui->videoWindow3) ch = 2;
            else if (videoWindow == ui->videoWindow4) ch = 3;
            
            if (ch >= 0) {
                setExpandedMode(ch, true);
            }
        }
    } else {
        // 其他按钮，保持原有逻辑
        QString str = QString("当前单击了控件 %1 的按钮 %2").arg(videoWindow->objectName()).arg(objName);
        qDebug() << str;
    }
}

// ============================================================================
// setExpandedMode —— 设置放大/缩小模式
// ============================================================================
// 作用：切换视频窗口的放大和缩小状态
//       放大时只显示选中的通道，缩小恢复2x2网格
// @param channel 要放大的通道号（0-3），-1表示恢复
// @param expanded true=放大，false=缩小
//
// 放大时 player 占满 (0,0,2,2)，缩小恢复 2x2；
// grid 的 columnStretch(0/1) 与 rowStretch(0/1) 都是 1（构造函数里显式声明）。
// ============================================================================
void frmVideoWindow::setExpandedMode(int channel, bool expanded)
{
    PlayerWidget* players[4] = {
        ui->videoWindow1, ui->videoWindow2,
        ui->videoWindow3, ui->videoWindow4
    };
    
    QGridLayout* gridLayout = ui->gridLayout;
    
    if (expanded) {
        // 放大模式：隐藏其他通道，只显示选中通道，并占满整个网格
        expandedChannel_ = channel;
        
        for (int i = 0; i < 4; i++) {
            if (i == channel) {
                players[i]->show();
                players[i]->setExpanded(true);
                gridLayout->removeWidget(players[i]);
                gridLayout->addWidget(players[i], 0, 0, 2, 2);
            } else {
                players[i]->hide();
                gridLayout->removeWidget(players[i]);
            }
        }
    } else {
        // 恢复四宫格模式
        expandedChannel_ = -1;
        
        for (int i = 0; i < 4; i++) {
            players[i]->show();
            players[i]->setExpanded(false);
            gridLayout->removeWidget(players[i]);
        }
        gridLayout->addWidget(players[0], 0, 0);
        gridLayout->addWidget(players[1], 0, 1);
        gridLayout->addWidget(players[2], 1, 0);
        gridLayout->addWidget(players[3], 1, 1);
    }
}

// ============================================================================
// playerWidget —— 获取指定通道的播放器控件
// ============================================================================
// 作用：根据通道号（0-3）返回对应的 PlayerWidget 指针
//       通道号与 UI 控件的对应关系：0→videoWindow1, 1→videoWindow2, ...
// @param ch 通道号（0-3）
// @return 对应通道的 PlayerWidget 指针，无效通道返回 nullptr
// ============================================================================
PlayerWidget *frmVideoWindow::playerWidget(int ch)
{
    switch (ch) {
        case 0: return ui->videoWindow1;  // 通道0 → 第一个播放器
        case 1: return ui->videoWindow2;  // 通道1 → 第二个播放器
        case 2: return ui->videoWindow3;  // 通道2 → 第三个播放器
        case 3: return ui->videoWindow4;  // 通道3 → 第四个播放器
        default: return nullptr;          // 无效通道返回空指针
    }
}

// ============================================================================
// ONVIF 搜索与选择接入
// ============================================================================

void frmVideoWindow::ensureOnvifService()
{
    if (onvifService_) return;
    OnvifConfig onvif;
    QString error;
    if (!OnvifConfig::load(RuntimePaths::configFile(), &onvif, &error)) {
        qWarning() << "ONVIF disabled:" << error;
        return;
    }
    onvifThread_ = new QThread(this);
    onvifService_ = new OnvifService;
    onvifService_->setCredentials(onvif.username, onvif.password);
    onvifService_->setScanTimeout(onvif.scanTimeoutMs);
    onvifService_->moveToThread(onvifThread_);
    connect(onvifThread_, &QThread::started, onvifService_, &OnvifService::start);
    connect(onvifThread_, &QThread::finished, onvifService_, &QObject::deleteLater);
    onvifThread_->start();
    maxSelect_ = onvif.maxSelect;
}

void frmVideoWindow::startScanDialog()
{
    ensureOnvifService();
    if (!onvifService_) return;
    OnvifScanDialog dialog(onvifService_, maxSelect_, this);
    if (dialog.exec() != QDialog::Accepted) return;
    applySelectedCameras(dialog.selectedCameras(), dialog.annotated());
}

std::shared_ptr<Gb28181FrameFeed> frmVideoWindow::feedForSlot(int slot) const
{
    if (slot < 0 || slot >= 4) return {};
    return feeds_[static_cast<size_t>(slot)];
}

void frmVideoWindow::applySelectedCameras(const QVector<SelectedCamera> &cameras, bool annotated)
{
    for (auto &source : pushSources_) {
        if (source) source->stop();
        source.reset();
    }
    for (auto &feed : feeds_) feed.reset();

    PlayerWidget *players[4] = {ui->videoWindow1, ui->videoWindow2,
                                ui->videoWindow3, ui->videoWindow4};
    const int count = qMin(cameras.size(), 4);
    std::vector<Gb28181Manager::Binding> bindings;
    bindings.reserve(4);

    for (int i = 0; i < 4; ++i) {
        Gb28181Manager::Binding binding;
        binding.slot = i;
        if (i >= count) {
            if (players[i]) {
                players[i]->stopDecoder();
                players[i]->showNoSignal();
            }
            bindings.push_back(binding);
            continue;
        }
        const SelectedCamera &camera = cameras[i];
        VideoSourceCfg source;
        source.id = QStringLiteral("onvif-%1-%2").arg(camera.uuid, camera.profileToken);
        source.type = QStringLiteral("rtsp");
        source.url = camera.rtspUrl;
        source.width = camera.width;
        source.height = camera.height;
        source.fps = camera.fps;
        source.hardwareDecode = true;
        source.timeoutMs = 8000;
        source.reconnectMs = 3000;
        if (players[i]) {
            players[i]->stopDecoder();
            players[i]->open(source, i);
            if (annotated) {
                auto feed = std::make_shared<Gb28181FrameFeed>();
                auto push = std::make_unique<AnnotatedPushSource>(players[i]->decoder(), feed,
                                                                  camera.fps > 0 ? camera.fps : 25);
                push->start();
                feeds_[static_cast<size_t>(i)] = feed;
                pushSources_[static_cast<size_t>(i)] = std::move(push);
            }
        }
        binding.active = true;
        binding.annotated = annotated;
        binding.rtspUrl = camera.rtspUrl;
        binding.width = camera.width > 0 ? camera.width : 1920;
        binding.height = camera.height > 0 ? camera.height : 1080;
        binding.fps = camera.fps > 0 ? camera.fps : 25;
        binding.feed = feedForSlot(i);
        bindings.push_back(binding);
    }

    if (gb28181_) gb28181_->applyBindings(bindings);
    selection_ = cameras.mid(0, count);
    annotated_ = annotated;
    if (sourceLabel_)
        sourceLabel_->setText(QStringLiteral("视频源：已接入 %1 路网络摄像机（国标推流：%2）")
                                  .arg(selection_.size())
                                  .arg(annotated ? QStringLiteral("识别流") : QStringLiteral("原始流")));
}
