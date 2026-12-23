// 文件：equipment_recognition_dialog.cpp
// 职责：工前设备清点对话框实现（caichao 分支合入），
//       后台 QThread + Worker(moveToThread) 执行 NPU 设备检测，结果回 GUI 线程渲染
#include "equipment_recognition_dialog.h"
#include "tool_catalog_dialog.h"
#include "count_gallery.h"
#include "qthelper.h"
#include "theme.h"

#include <QAbstractItemView>
#include <QColor>
#include <QGroupBox>
#include <QHeaderView>
#include <QMessageBox>
#include <QPixmap>
#include <QSpinBox>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QFileInfo>

#include <algorithm>
#include <utility>

#include "qt_image_utils.h"
#include "alarm_labels.h"

namespace {
/**
 * @class EquipmentRecognitionWorker
 * @brief 识别任务执行体：整段 processPhotos 在工作线程同步跑（含 NPU 推理与落盘），
 *        仅通过 finished/failed 信号跨线程汇报，不触碰任何 Qt 控件。
 *
 * 路径转换用 toUtf8()（板端文件系统路径按 UTF-8 字节序处理）；
 * 所有 C++ 异常在此拦截转为 QString 消息——绝不允许多态异常穿越线程边界。
 * 注意 Worker 持有 service_ 的 shared_ptr：即使对话框提前销毁，
 * 服务对象也会被 Worker 续命到 run() 结束，避免悬垂引用。
 */
class EquipmentRecognitionWorker : public QObject {
    Q_OBJECT
public:
    EquipmentRecognitionWorker(int task_id, QStringList paths,
                               std::shared_ptr<EquipmentInventoryService> service,
                               int phase)
        : task_id_(task_id), paths_(std::move(paths)), service_(std::move(service)), phase_(phase) {}

public slots:
    void run() {
        try {
            std::vector<std::string> source_paths;
            source_paths.reserve(paths_.size());
            for (const auto& path : paths_)
                source_paths.push_back(path.toUtf8().toStdString());
            qInfo() << "[equipment-ui] worker start task=" << task_id_ << "phase=" << phase_
                    << "paths=" << paths_;
            emit finished(service_->processPhotos(task_id_, source_paths, phase_));
        } catch (const std::exception& error) {
            emit failed(QString::fromUtf8(error.what()));
        } catch (...) {
            emit failed(QStringLiteral("设备识别发生未知错误"));
        }
    }

signals:
    void finished(const EquipmentTaskResult& result);
    void failed(const QString& message);

private:
    int task_id_;
    QStringList paths_;
    std::shared_ptr<EquipmentInventoryService> service_;
    int phase_;
};
}

EquipmentRecognitionDialog::EquipmentRecognitionDialog(
    int task_id, const QStringList& paths,
    std::shared_ptr<EquipmentInventoryService> service,
    Phase phase, QWidget* parent)
    : QDialog(parent), task_id_(task_id), paths_(paths),
      service_(std::move(service)), phase_(phase) {
    qRegisterMetaType<EquipmentTaskResult>("EquipmentTaskResult");
    setupUi();
    // 用 singleShot(0) 把识别推迟到事件循环启动后：
    // 先让 exec() 绘制出"正在识别..."+忙碌进度条，再进入耗时流程
    QTimer::singleShot(0, this, &EquipmentRecognitionDialog::startRecognition);
}

EquipmentRecognitionDialog::~EquipmentRecognitionDialog() {
    // quit() 只结束工作线程的事件循环，无法打断正在执行的 processPhotos；
    // wait() 会阻塞 GUI 直到识别自然结束——关窗表现为短暂无响应，属已知行为
    if (recognition_thread_ && recognition_thread_->isRunning()) {
        recognition_thread_->quit();
        recognition_thread_->wait();
    }
}

void EquipmentRecognitionDialog::setupUi() {
    setWindowTitle(phase_ == Registration ? QStringLiteral("工前工具清点")
                                          : QStringLiteral("工后工具清点"));
    setProperty("countScreen",true);

    setStyleSheet(QString("QDialog { background: %1; color: %2; }").arg(theme::color(theme::BG), theme::color(theme::TEXT)));

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(24, 24, 24, 24);
    root->setSpacing(16);

    auto* header = new QHBoxLayout;
    status_label_ = new QLabel(QStringLiteral("正在识别..."), this);
    status_label_->setStyleSheet(QString("color:%1; font-size:%2px; font-weight:600;")
                                     .arg(theme::color(theme::ACCENT))
                                     .arg(theme::FS_CARD));
    header->addWidget(status_label_);
    header->addSpacing(24);
    total_label_ = new QLabel(QString(), this);
    total_label_->setStyleSheet(theme::text(theme::SUCCESS, theme::FS_PAGE, true));
    header->addWidget(total_label_);
    progress_ = new QProgressBar(this);
    progress_->setRange(0, 0);
    progress_->setFixedWidth(180);
    progress_->setTextVisible(false);
    header->addWidget(progress_);
    header->addStretch();
    root->addLayout(header);

    table_ = new QTableWidget(this);
    table_->setColumnCount(2);
    table_->setHorizontalHeaderLabels({QStringLiteral("工具照片"), QStringLiteral("清点明细")});
    table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Fixed);
    table_->setColumnWidth(1, 280);
    table_->verticalHeader()->setVisible(false);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->setSelectionMode(QAbstractItemView::NoSelection);
    table_->setEnabled(false);
    root->addWidget(table_, 1);

    // ── 人工修正区：识别完成后每标签一行，步进调增减，"补录工具"走目录弹窗 ──
    auto* adjust_box = new QGroupBox(QStringLiteral("人工修正"), this);
    // margin-top 必须容得下标题字号，否则组名左上角被裁（离屏渲染实测踩过）
    adjust_box->setStyleSheet(QString(
        "QGroupBox { color:%1; font-size:%2px; font-weight:600; border:2px solid %3; border-radius:12px; margin-top:%4px; }"
        "QGroupBox::title { subcontrol-origin: margin; subcontrol-position: top left; left:14px; }")
        .arg(theme::color(theme::TEXT)).arg(theme::FS_CARD).arg(theme::color(theme::BORDER))
        .arg(theme::FS_CARD + 10));
    auto* adjust_lay = new QVBoxLayout(adjust_box);
    adjust_table_ = new QTableWidget(0, 4, adjust_box);
    adjust_table_->setHorizontalHeaderLabels(
        {QStringLiteral("名称"), QStringLiteral("AI 数"), QStringLiteral("修正"), QStringLiteral("最终")});
    adjust_table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    adjust_table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    adjust_table_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Fixed);
    adjust_table_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    adjust_table_->setColumnWidth(2, 220);
    adjust_table_->verticalHeader()->setVisible(false);
    adjust_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    adjust_table_->setSelectionMode(QAbstractItemView::NoSelection);
    adjust_table_->setMaximumHeight(300);
    adjust_table_->setEnabled(false);
    adjust_lay->addWidget(adjust_table_);
    auto* adjust_btns = new QHBoxLayout;
    add_tool_btn_ = new QPushButton(QStringLiteral("补录工具"), adjust_box);
    add_tool_btn_->setMinimumSize(160, 52);
    add_tool_btn_->setStyleSheet(theme::miniButton(theme::ACCENT));
    add_tool_btn_->setEnabled(false);
    connect(add_tool_btn_, &QPushButton::clicked, this, &EquipmentRecognitionDialog::onAddTool);
    adjust_btns->addStretch();
    adjust_btns->addWidget(add_tool_btn_);
    adjust_lay->addLayout(adjust_btns);
    root->addWidget(adjust_box);

    auto* buttons = new QHBoxLayout;
    previous_button_ = new QPushButton(QStringLiteral("上一步"), this);
    cancel_button_ = new QPushButton(QStringLiteral("取消"), this);
    confirm_button_ = new QPushButton(QStringLiteral("确认"), this);
    previous_button_->setEnabled(false);
    confirm_button_->setEnabled(false);
    previous_button_->setText(tr("‹  返回"));
    previous_button_->setStyleSheet(theme::miniButton(theme::FIELD));
    header->insertWidget(0,previous_button_);
    buttons->addStretch();
    buttons->addWidget(cancel_button_);
    confirm_button_->setStyleSheet(theme::miniButton(theme::ACCENT));
    buttons->addWidget(confirm_button_);
    root->addLayout(buttons);
    connect(previous_button_, &QPushButton::clicked, this, &EquipmentRecognitionDialog::onPrevious);
    connect(cancel_button_, &QPushButton::clicked, this, &EquipmentRecognitionDialog::onCancel);
    connect(confirm_button_, &QPushButton::clicked, this, &EquipmentRecognitionDialog::onConfirm);
}

/**
 * @brief 启动识别后台线程（标准 Worker→QThread 模式）
 *
 * 线程安全要点：
 *   - QThread 以 this 为 parent，随对话框析构统一回收；本对话框每个实例
 *     只启动一条识别线程（"上一步"走 reject 后由调用方重建整个对话框）；
 *   - worker 不 setParent，所有权交给线程：finished/failed → quit，
 *     thread finished → worker deleteLater，闭环无泄漏；
 *   - worker→dialog 的信号跨线程，Qt 自动按队列连接投递到 GUI 线程，
 *     槽内可安全操作控件。
 */
void EquipmentRecognitionDialog::startRecognition() {
    if (!service_) {
        onRecognitionError(QStringLiteral("设备识别服务未初始化"));
        return;
    }
    recognition_thread_ = new QThread(this);
    auto* worker = new EquipmentRecognitionWorker(task_id_, paths_, service_, phase_);
    worker->moveToThread(recognition_thread_);
    connect(recognition_thread_, &QThread::started, worker, &EquipmentRecognitionWorker::run);
    connect(worker, &EquipmentRecognitionWorker::finished,
            this, &EquipmentRecognitionDialog::onRecognitionFinished);
    connect(worker, &EquipmentRecognitionWorker::failed,
            this, &EquipmentRecognitionDialog::onRecognitionError);
    connect(worker, &EquipmentRecognitionWorker::finished,
            recognition_thread_, &QThread::quit);
    connect(worker, &EquipmentRecognitionWorker::failed,
            recognition_thread_, &QThread::quit);
    connect(recognition_thread_, &QThread::finished, worker, &QObject::deleteLater);
    recognition_thread_->start();
}

QString EquipmentRecognitionDialog::countsText(const std::map<std::string, int>& counts) {
    if (counts.empty()) return QStringLiteral("未检测到目标");
    QStringList parts;
    for (const auto& item : counts) {
        // 模型标签是 labels.txt 的英文原文，本机展示统一走中文映射
        const QString labelZh =
            alarm_labels::classNameZh(QString::fromUtf8(item.first.c_str()));
        parts << QStringLiteral("%1: %2").arg(labelZh).arg(item.second);
    }
    return parts.join(QStringLiteral("\n"));
}

void EquipmentRecognitionDialog::onRecognitionFinished(const EquipmentTaskResult& result) {
    qInfo() << "[equipment-ui] finished success=" << result.success
            << "photos=" << result.photos.size()
            << "error=" << QString::fromUtf8(result.error_message.c_str());
    if (!result.success) {
        onRecognitionError(QString::fromUtf8(result.error_message.c_str()));
        return;
    }
    result_ = result;
    renderResults();
    buildAdjustRows();
    status_label_->setText(QStringLiteral("识别完成"));
    status_label_->setStyleSheet(QString("color:%1; font-size:%2px; font-weight:600;")
                                     .arg(theme::color(theme::SUCCESS))
                                     .arg(theme::FS_CARD));
    int total=0;
    for(const auto &item:result_.total_counts) total+=item.second;
    total_label_->setText(tr("%1 类  %2 件").arg(result_.total_counts.size()).arg(total));
    progress_->setVisible(false);
    table_->setEnabled(true);
    adjust_table_->setEnabled(true);
    add_tool_btn_->setEnabled(true);
    previous_button_->setEnabled(true);
    confirm_button_->setEnabled(true);
}

void EquipmentRecognitionDialog::onRecognitionError(const QString& message) {
    progress_->setVisible(false);
    status_label_->setText(QStringLiteral("识别失败"));
    QMessageBox::critical(this, QStringLiteral("设备识别失败"), message);
    previous_button_->setEnabled(true);
}

void EquipmentRecognitionDialog::renderResults() {
    table_->setRowCount(0);
    for (const auto& photo : result_.photos) {
        const QString path = QString::fromUtf8(photo.processed_path.c_str());
        qInfo() << "[equipment-ui] render processed=" << path
                << "exists=" << QFileInfo(path).exists() << "size=" << QFileInfo(path).size();
        const int row = table_->rowCount();
        table_->insertRow(row);
        auto *image=new CountGallery;
        image->setImages({path},{});
        table_->setCellWidget(row,0,image);

        auto* counts = new QLabel(countsText(photo.counts), table_);
        counts->setAlignment(Qt::AlignCenter);
        counts->setStyleSheet(QString("color:%1; font-size:%2px; font-weight:600;")
                                  .arg(theme::color(theme::TEXT))
                                  .arg(theme::FS_CARD));
        counts->setMinimumWidth(220);
        table_->setCellWidget(row, 1, counts);
        counts->setWordWrap(true);
        table_->setRowHeight(row,qMax(qMax(270,table_->viewport()->height()-2),counts->heightForWidth(254)+24));
    }
}

// ── 人工修正表 ──────────────────────────────────────────────────────────────
// 行键存 Qt::UserRole：AI 行用英文标签（与检测行同键天然合并），补录行用
// 目录合并键；"修正"列是相对 AI 数的增减（下限 -AI 数 = 全判误检）。
void EquipmentRecognitionDialog::buildAdjustRows() {
    adjust_table_->setRowCount(0);
    for (const auto& item : result_.total_counts) {
        const QString key = QString::fromUtf8(item.first.c_str());
        addAdjustRow(key, alarm_labels::classNameZh(key), item.second);
    }
}

void EquipmentRecognitionDialog::addAdjustRow(const QString& key, const QString& zhName, int aiCount) {
    for (int i = 0; i < adjust_table_->rowCount(); ++i)
        if (adjust_table_->item(i, 0)->data(Qt::UserRole).toString() == key) return;  // 同键不重复建行
    const int row = adjust_table_->rowCount();
    adjust_table_->insertRow(row);
    auto* name = new QTableWidgetItem(zhName);
    name->setData(Qt::UserRole, key);
    name->setData(Qt::UserRole + 1, aiCount);
    adjust_table_->setItem(row, 0, name);
    auto* ai = new QTableWidgetItem(QString::number(aiCount));
    ai->setTextAlignment(Qt::AlignCenter);
    adjust_table_->setItem(row, 1, ai);
    auto* spin = new QSpinBox(adjust_table_);
    spin->setRange(-aiCount, 999);
    spin->setValue(0);
    spin->setMinimumHeight(48);
    spin->setStyleSheet(QString("QSpinBox { background:%1; color:%2; border:2px solid %3; border-radius:8px; font-size:%4px; }")
                            .arg(theme::color(theme::FIELD), theme::color(theme::TEXT), theme::color(theme::BORDER))
                            .arg(theme::FS_CARD));
    connect(spin, QOverload<int>::of(&QSpinBox::valueChanged),
            this, &EquipmentRecognitionDialog::onDeltaChanged);
    auto wrap = new QWidget(adjust_table_);
    auto* wrapLay = new QHBoxLayout(wrap);
    wrapLay->setContentsMargins(6, 4, 6, 4);
    wrapLay->addWidget(spin);
    adjust_table_->setCellWidget(row, 2, wrap);
    auto* final = new QTableWidgetItem(QString::number(aiCount));
    final->setTextAlignment(Qt::AlignCenter);
    final->setForeground(QColor(theme::color(theme::ACCENT)));
    adjust_table_->setItem(row, 3, final);
    adjust_table_->setRowHeight(row, 64);
}

void EquipmentRecognitionDialog::onDeltaChanged() {
    int classes = 0;
    int pieces = 0;
    for (int row = 0; row < adjust_table_->rowCount(); ++row) {
        const int ai = adjust_table_->item(row, 0)->data(Qt::UserRole + 1).toInt();
        const auto* spin = adjust_table_->cellWidget(row, 2)->findChild<QSpinBox*>();
        const int final = ai + (spin ? spin->value() : 0);
        adjust_table_->item(row, 3)->setText(QString::number(final));
        if (final > 0) { ++classes; pieces += final; }
    }
    total_label_->setText(tr("%1 类  %2 件").arg(classes).arg(pieces));
}

void EquipmentRecognitionDialog::onAddTool() {
    if (!service_) return;
    ToolCatalogDialog dlg(service_->catalog(), this);
    if (dlg.exec() != QDialog::Accepted) return;
    // 弹窗一次可确认多件：已有同键行直接在"修正"列累加，没有则新建行
    for (auto it = dlg.selections().constBegin(); it != dlg.selections().constEnd(); ++it) {
        const QString key = it.key();
        int existing = -1;
        for (int i = 0; i < adjust_table_->rowCount(); ++i) {
            if (adjust_table_->item(i, 0)->data(Qt::UserRole).toString() == key) { existing = i; break; }
        }
        if (existing >= 0) {
            if (auto* spin = adjust_table_->cellWidget(existing, 2)->findChild<QSpinBox*>())
                spin->setValue(spin->value() + it.value());
            continue;
        }
        const QString zh = dlg.displayNames().value(key, alarm_labels::classNameZh(key));
        addAdjustRow(key, zh, 0);
        if (auto* spin = adjust_table_->cellWidget(adjust_table_->rowCount() - 1, 2)
                             ->findChild<QSpinBox*>())
            spin->setValue(it.value());
    }
}

// 负 delta：把该标签置信度最低的 |delta| 个未排除检测行标为误检（哪一框最可疑，
// 模型分数是唯一可依据的顺序）；正 delta：计入 manual_adds（无框，挂空照片行）。
void EquipmentRecognitionDialog::applyAdjustments() {
    result_.manual_adds.clear();
    for (int row = 0; row < adjust_table_->rowCount(); ++row) {
        const QString key = adjust_table_->item(row, 0)->data(Qt::UserRole).toString();
        const auto* spin = adjust_table_->cellWidget(row, 2)->findChild<QSpinBox*>();
        const int delta = spin ? spin->value() : 0;
        const std::string label = key.toUtf8().toStdString();
        if (delta > 0) {
            result_.manual_adds[label] += delta;
            continue;
        }
        if (delta == 0) continue;
        std::vector<EquipmentDetection*> candidates;
        for (auto& photo : result_.photos)
            for (auto& det : photo.detections)
                if (!det.excluded && det.label == label) candidates.push_back(&det);
        std::sort(candidates.begin(), candidates.end(),
                  [](const EquipmentDetection* a, const EquipmentDetection* b) {
                      return a->confidence < b->confidence;
                  });
        for (int i = 0; i < qMin(-delta, static_cast<int>(candidates.size())); ++i)
            candidates[i]->excluded = true;
    }
}

void EquipmentRecognitionDialog::onPrevious() { done(3); }  // Accepted 之外的标准码：调用方回到选照步骤

void EquipmentRecognitionDialog::onCancel() {
    // done(2) 为自定义结果码（既非 Accepted 也非 Rejected）：
    // 登记流程中调用方据此把任务整体删除；注销流程仅关闭窗口
    if (QtHelper::askConfirm(this, QStringLiteral("确认取消"),
                             QStringLiteral("取消本次设备清点？已确认的历史记录会保留。"))
        == QMessageBox::Ok)
        done(2);
}

void EquipmentRecognitionDialog::onConfirm() {
    // 人工修正先折算到 result_（排除行 + 补录行），再整体落库；
    // 只有 saveResult 成功才 accept()，失败保留界面让用户重试/取消
    applyAdjustments();
    if (!service_->saveResult(result_)) {
        QMessageBox::critical(this, QStringLiteral("错误"), QStringLiteral("保存设备盘点结果失败"));
        return;
    }
    accept();
}

// EquipmentRecognitionWorker 带 Q_OBJECT 且定义在本 .cpp 内，
// 必须尾部包含该 moc 产物，否则 vtable 链接失败（AUTOMOC 生成）
#include "equipment_recognition_dialog.moc"
