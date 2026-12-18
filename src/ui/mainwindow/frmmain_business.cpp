/**
 * @file frmmain_business.cpp
 * @brief 人员点名与设备盘点业务页面及服务的装配。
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
#include "construction_session.h"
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
// 人员点名 / 设备盘点业务模块
// ==========================================

/**
 * @brief 初始化人员点名/设备盘点模块
 * 两个业务页装进各自的 QDialog（窗口级模态），由智能识别页卡片通过
 * rollCallRequested / equipmentRequested 信号拉起。
 *
 * 初始化顺序是硬约束：
 *   1. 必须先 initRollCallService()——EquipmentInventoryService 的构造函数
 *      以 RollCallService 为依赖（两者共用 roll_call.db 的同一张 task 表，
 *      盘点任务也登记在该表，type="equipment_registration"）；
 *   2. 点名服务初始化失败只弹 warning、不中断启动：RollCallWidget 收到空的
 *      shared_ptr 后所有取数路径早退（service_ 判空），页面降级为空白列表，
 *      保证主监控功能不受业务模块拖累；失败同时把对应卡片置灰（构造参数
 *      rollCallAvailable/equipmentAvailable），避免用户点进一个空弹窗；
 *   3. 对话框使用窗口级模态（WindowModal），点名详情是非模态顶层窗口
 *      （RollCallWidget::showTaskDetailDialog），可与其并行操作。
 */
void frmMain::initBusinessPages()
{
    QString ws = qEnvironmentVariable("IDGE_WORKSPACE");
    if (ws.isEmpty()) ws = QDir::currentPath();
    workspace_ = ws.toStdString();

    const bool rollCallOk = initRollCallService();
    if (!rollCallOk) {
        QMessageBox::warning(this, "警告", "人员点名服务初始化失败");
    }

    // 窗口级模态对话框底部提供关闭按钮，保证触屏可操作。
    auto addCloseBar = [](QDialog *dlg, QVBoxLayout *lay) {
        QHBoxLayout *bar = new QHBoxLayout();
        bar->setContentsMargins(16, 4, 16, 12);
        bar->addStretch();
        QPushButton *close = new QPushButton(QStringLiteral("关闭"));
        close->setMinimumWidth(120);
        close->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
        bar->addWidget(close);
        lay->addLayout(bar);
        QObject::connect(close, &QPushButton::clicked, dlg, &QDialog::accept);
    };

    rollCallWidget_ = new RollCallWidget();
    rollCallWidget_->setService(rollCallService_);
    rollCallDialog_ = new QDialog(this);
    rollCallDialog_->setWindowTitle(QStringLiteral("人员点名"));
    rollCallDialog_->resize(1400, 860);
    rollCallDialog_->setWindowModality(Qt::WindowModal);
    rollCallDialog_->setStyleSheet(QStringLiteral("QDialog { background:%1; }").arg(theme::color(theme::BG)));
    auto* rollLayout = new QVBoxLayout(rollCallDialog_);
    rollLayout->setContentsMargins(0, 0, 0, 0);
    rollLayout->addWidget(rollCallWidget_);
    addCloseBar(rollCallDialog_, rollLayout);

    // 设备盘点（初始化失败与点名同级弹窗提示）
    const bool equipmentOk = initEquipmentService();
    if (!equipmentOk) {
        QMessageBox::warning(this, "警告",
                             "设备盘点服务初始化失败：模型库中未找到可用检测模型");
    }
    equipmentWidget_ = new EquipmentInventoryWidget();
    equipmentWidget_->setServices(equipmentService_, rollCallService_);
    equipmentDialog_ = new QDialog(this);
    equipmentDialog_->setWindowTitle(QStringLiteral("设备盘点"));
    equipmentDialog_->resize(1400, 860);
    equipmentDialog_->setWindowModality(Qt::WindowModal);
    equipmentDialog_->setStyleSheet(QStringLiteral("QDialog { background:%1; }").arg(theme::color(theme::BG)));
    auto* equipLayout = new QVBoxLayout(equipmentDialog_);
    equipLayout->setContentsMargins(0, 0, 0, 0);
    equipLayout->addWidget(equipmentWidget_);
    addCloseBar(equipmentDialog_, equipLayout);

    // 智能识别页（人员点名 / 设备盘点卡片）
    // 可用性在构造时传入：服务先初始化完，卡片一出现就是终态（置灰卡片不响应点击）
    smartRecognitionWidget_ = new SmartRecognitionWidget(workspace_, rollCallOk, equipmentOk);
    connect(smartRecognitionWidget_, &SmartRecognitionWidget::rollCallRequested,
            this, &frmMain::showRollCallDialog);
    connect(smartRecognitionWidget_, &SmartRecognitionWidget::equipmentRequested,
            this, &frmMain::showEquipmentDialog);
    smartPage_ = new QWidget();
    // 容器铺不透明底，避免切页时露出上一帧像素。
    smartPage_->setAutoFillBackground(true);
    QPalette smartPal = smartPage_->palette();
    smartPal.setColor(QPalette::Window, QColor(theme::color(theme::BG)));
    smartPage_->setPalette(smartPal);
    smartPage_->setLayout(new QVBoxLayout());
    smartPage_->layout()->addWidget(smartRecognitionWidget_);
    ui->stackedWidget->addWidget(smartPage_);
}

// 智能识别页卡片入口：每次打开前刷新列表，保证弹窗与数据库一致
void frmMain::showRollCallDialog()
{
    if (!rollCallDialog_) return;
    if (rollCallWidget_) rollCallWidget_->refreshTaskList();
    rollCallDialog_->show();
    rollCallDialog_->raise();
    rollCallDialog_->activateWindow();
}

/**
 * @brief 弹出设备盘点任务页（窗口级模态）
 *
 * 先 refreshTaskList() 再 show()，因为任务可能被点名侧改动（两个服务共用同一张 task 表）。
 * 宿主对话框使用 show() + WindowModal，详情页是非模态顶层窗口。
 * 判空覆盖宿主对话框尚未创建或初始化失败的情形。
 */
void frmMain::showEquipmentDialog()
{
    if (!equipmentDialog_) return;
    if (equipmentWidget_) equipmentWidget_->refreshTaskList();
    equipmentDialog_->show();
    equipmentDialog_->raise();
    equipmentDialog_->activateWindow();
}

// 点名服务资源约定（根目录 = 环境变量 IDGE_WORKSPACE，缺省回退当前工作目录）：
//   model/face/ 下两件套权重：detection.rknn(SCRFD 检测)、recognition.rknn(特征比对)，
//   由进程内 InProcessFaceRecognizer 常驻加载；
//   数据统一放 data/roll_call_data/（SQLite: roll_call.db）
bool frmMain::initRollCallService()
{
    rollCallService_ = std::make_shared<RollCallService>();
    const std::string ws = workspace_;
    const bool success = rollCallService_->initialize(
        ws + "/model/face/detection/model.rknn",
        ws + "/model/face/recognition/model.rknn",
        RuntimePaths::rollCallDb(QString::fromStdString(ws)).toStdString(),
        RuntimePaths::rollCallDir(QString::fromStdString(ws)).toStdString());
    if (success) {
        rollCallService_->getDatabase()->setPlanProvider([] {
            return session::ConstructionSession::instance().snapshot().taskId.toStdString();
        });
        qDebug() << "RollCallService initialized successfully";
    }
    return success;
}

// 盘点模型清单解析（启动 init 与模型库变更 reload 共用的单一口径）：
//   - 基础槽：ppe 模型（人员/PPE 检测）；
//   - fire 槽：库内 id 含 "fire" 的模型（导入明火 .rknn 即自动生效），未入库则跳过；
//   - tools 槽：库内 id 含 "tools" 的模型（24 类工器具），
//     与 fire 同款自动探测：导入即进盘点清单，未入库则跳过。
//   同名任务有多代权重并存（yolo11n-* / yolo11s-*）时优先新代，缺新代回退旧代。
// 核分配在服务层：首个模型绑 NPU 核0、其余核1（主检测流水线预算留核2）
std::vector<EquipmentModelConfig> frmMain::equipmentModelConfigsFromLibrary()
{
    ModelRegistry &reg = ModelRegistry::instance();
    std::vector<EquipmentModelConfig> models;

    // ids() 按目录名升序，优先选择 yolo11s-* 代次。
    auto prefer_newer = [](const QStringList &ids) -> QString {
        for (const QString &id : ids)
            if (id.startsWith(QStringLiteral("yolo11s"), Qt::CaseInsensitive))
                return id;
        return ids.isEmpty() ? QString() : ids.first();
    };

    QStringList base_ids;
    for (const QString &id : {QStringLiteral("yolo11s-ppe"), QStringLiteral("yolo11n-ppe")}) {
        if (reg.contains(id)) base_ids.append(id);
    }
    const QString base_id = prefer_newer(base_ids);
    if (!base_id.isEmpty()) {
        models.push_back({"", reg.modelPath(base_id).toStdString(),
                          reg.labelPath(base_id).toStdString()});
    }
    QStringList fire_ids, tools_ids;
    for (const QString &id : reg.ids()) {
        if (id == base_id)
            continue;
        if (id.contains("fire", Qt::CaseInsensitive))
            fire_ids.append(id);
        else if (id.contains("tools", Qt::CaseInsensitive))
            tools_ids.append(id);
    }
    const QString fire_id = prefer_newer(fire_ids);
    const QString tools_id = prefer_newer(tools_ids);
    if (!fire_id.isEmpty()) {
        models.push_back({"", reg.modelPath(fire_id).toStdString(),
                          reg.labelPath(fire_id).toStdString()});
    } else {
        qWarning() << "明火模型未入库，暂用 PPE 基础模型盘点";
    }
    if (!tools_id.isEmpty()) {
        models.push_back({"", reg.modelPath(tools_id).toStdString(),
                          reg.labelPath(tools_id).toStdString()});
    }
    return models;
}

/**
 * @brief 创建设备盘点服务并加载模型
 * @return false = 模型库里没有任何可用盘点模型（调用方弹警告、卡片置灰）
 *
 * ⚠ 必须在 initRollCallService() **之后**调用：构造时把 rollCallService_ 交给它，
 *   两者共用 roll_call.db 的同一张 task 表（盘点任务 type="equipment_registration"），
 *   task_id 两侧可互用。点名服务允许为空，服务层按此实现；此处只检查模型清单是否为空。
 * 失败时 equipmentService_ 仍是一个"存在但未 ready"的实例，页面按 isReady() 置灰创建钮。
 */
bool frmMain::initEquipmentService()
{
    equipmentService_ = std::make_shared<EquipmentInventoryService>(rollCallService_);
    const std::vector<EquipmentModelConfig> models = equipmentModelConfigsFromLibrary();
    if (models.empty()) {
        qWarning() << "设备盘点初始化失败：模型库中无可用盘点模型（ppe/明火/工器具均未入库）";
        return false;
    }
    return equipmentService_->initialize(models);
}

// 模型库变更后热更新盘点模型：沿用原服务实例，initialize 失败时保持旧模型。
// 页面与对话框持有 shared_ptr，无需重新注入。
void frmMain::reloadEquipmentService()
{
    if (!equipmentService_) return;
    const std::vector<EquipmentModelConfig> models = equipmentModelConfigsFromLibrary();
    // 清单未变且模型已就绪：导入的是与盘点无关的模型（helmet 等），免无谓的 NPU 重载
    if (equipmentService_->isReady() && equipmentService_->modelConfigs() == models) return;
    if (models.empty() || !equipmentService_->initialize(models)) {
        log("model", "盘点模型重载失败，保持原模型继续工作");
        QMessageBox::warning(this, "盘点模型重载失败",
                             "新模型加载失败或库中无可用模型，盘点保持使用原模型");
        return;
    }
    log("model", QString("盘点模型热更新成功：%1 个模型").arg(models.size()));
}
