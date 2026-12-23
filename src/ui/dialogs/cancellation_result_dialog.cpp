/*
注销识别对话框（文件：cancellation_result_dialog.cpp，实现 CancellationResultDialog）,
处理注销流程
后台线程：调用 service_->matchCancellation() 将注销照片与已登记人脸匹配
匹配表格：
登记人脸图 | 注销人脸图 | 说明（注销匹配/未登记/未注销）| 相似度
用于人工核对哪些人已注销
注销人数计数器：自动统计匹配成功的人数
确认：更新任务状态为已注销，保存匹配记录
*/
// 实现约定：本文件所有中文 UI 文案写作 QStringLiteral("\uXXXX") 转义，
// 规避不同编译器/编辑器对源文件 UTF-8 BOM 处理的差异（防止乱码），并非笔误。
#include "cancellation_result_dialog.h"
#include "theme.h"
#include "photo_selection_widget.h"
#include "qt_image_utils.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QPushButton>
#include <QMessageBox>
#include <QApplication>
#include <QHeaderView>
#include <QTimer>
#include <QMetaType>

Q_DECLARE_METATYPE(CancellationProcessResult)

namespace {
// 匹配表头像单元格：固定 240x190、IgnoreAspectRatio 拉伸填满（登记/注销两列
// 头像来自同尺寸人脸裁剪，拉伸不失真）；loadPixmapSafe 兜底解码失败
QWidget* imageCell(const std::string& path, QWidget* parent) {
    auto* label = new QLabel(parent);
    label->setFixedSize(240, 190);
    label->setAlignment(Qt::AlignCenter);
    label->setStyleSheet(QString("background: %1; border: 1px solid %2; border-radius: 8px;").arg(theme::color(theme::FIELD), theme::color(theme::HOVER)));
    const QPixmap pixmap = loadPixmapSafe(QString::fromUtf8(path.c_str()));
    if (!pixmap.isNull())
        label->setPixmap(pixmap.scaled(label->size(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation));
    else
        label->setText(path.empty() ? QStringLiteral("-") : QStringLiteral("图片无法加载"));
    return label;
}

/**
 * @class CancellationWorker
 * @brief 注销匹配执行体：在工作线程同步跑 matchCancellation（SCRFD 检测 +
 *        特征比对，占用 NPU），finished/error 跨线程回报，不触碰控件。
 * 路径用 toUtf8() 转字节序；异常统一拦截转成消息，不穿越线程边界。
 * service_ 持 shared_ptr，保证对话框提前销毁时服务对象存活到 run() 结束。
 */
class CancellationWorker : public QObject {
    Q_OBJECT
public:
    CancellationWorker(int task_id, QStringList paths, std::shared_ptr<RollCallService> service)
        : task_id_(task_id), paths_(std::move(paths)), service_(std::move(service)) {}

public slots:
    void run() {
        try {
            std::vector<std::string> paths;
            paths.reserve(paths_.size());
            for (const auto& path : paths_)
                paths.push_back(path.toUtf8().toStdString());
            emit finished(service_->matchCancellation(task_id_, paths));
        } catch (const std::exception& e) {
            emit error(QString::fromUtf8(e.what()));
        } catch (...) {
            emit error(QStringLiteral("识别过程发生未知错误"));
        }
    }

signals:
    void finished(const CancellationProcessResult& result);
    void error(const QString& message);

private:
    int task_id_;
    QStringList paths_;
    std::shared_ptr<RollCallService> service_;
};
}

// 构造：qRegisterMetaType 供跨线程队列连接搬运 CancellationProcessResult；
// 界面一次性搭好（表格初始禁用、上一步/确认初始禁用），
// singleShot(0) 延迟到事件循环后启动识别，先呈现"正在识别..."+忙碌条
CancellationResultDialog::CancellationResultDialog(int id, const QStringList& paths,
                                                     std::shared_ptr<RollCallService> service,
                                                     QWidget* parent)
    : QDialog(parent), taskId_(id), paths_(paths), service_(std::move(service)) {
    qRegisterMetaType<CancellationProcessResult>("CancellationProcessResult");
    setWindowTitle(QStringLiteral("工后人员清点"));
    setProperty("countScreen",true);


    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(24, 24, 24, 24);
    layout->setSpacing(16);

    auto* header = new QHBoxLayout;
    status_ = new QLabel(QStringLiteral("\u6b63\u5728\u8bc6\u522b\u4e2d..."), this);
    status_->setStyleSheet(QString("color: %1; font-size:%2px; font-weight: 600;")
                               .arg(theme::color(theme::ACCENT))
                               .arg(theme::FS_CARD));
    header->addWidget(status_);
    header->addSpacing(20);
    header->addWidget(new QLabel(QStringLiteral("匹配人数"), this));
    count_ = new QSpinBox(this);
    count_->setRange(0, 10000);
    count_->setReadOnly(true);
    count_->setButtonSymbols(QAbstractSpinBox::NoButtons);
    count_->setMinimumHeight(40);
    count_->setEnabled(false);
    header->addWidget(count_);
    loading_ = new QProgressBar(this);
    loading_->setRange(0, 0);
    loading_->setFixedWidth(180);
    loading_->setTextVisible(false);
    header->addWidget(loading_);
    header->addStretch();
    layout->addLayout(header);

    table_ = new QTableWidget(this);
    table_->setColumnCount(5);
    table_->setHorizontalHeaderLabels({QStringLiteral("工前人脸"), QStringLiteral("工后人脸"),
                                       QStringLiteral("\u8bf4\u660e"), QStringLiteral("\u76f8\u4f3c\u5ea6"),
                                       QStringLiteral("操作")});
    table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    table_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Fixed);
    table_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Fixed);
    table_->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Fixed);
    table_->setColumnWidth(2, 190);
    table_->setColumnWidth(3, 110);
    table_->setColumnWidth(4, 170);
    table_->verticalHeader()->setVisible(false);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->setSelectionMode(QAbstractItemView::NoSelection);
    table_->setEnabled(false);
    layout->addWidget(table_, 1);

    auto* buttons = new QHBoxLayout;
    previous_btn_ = new QPushButton(QStringLiteral("\u4e0a\u4e00\u6b65"), this);
    cancel_btn_ = new QPushButton(QStringLiteral("\u53d6\u6d88"), this);
    confirm_btn_ = new QPushButton(QStringLiteral("\u786e\u8ba4"), this);
    previous_btn_->setEnabled(false);
    confirm_btn_->setEnabled(false);
    previous_btn_->setText(tr("‹  返回"));
    previous_btn_->setStyleSheet(theme::miniButton(theme::FIELD));
    header->insertWidget(0,previous_btn_);
    buttons->addStretch();
    buttons->addWidget(cancel_btn_);
    confirm_btn_->setStyleSheet(theme::miniButton(theme::ACCENT));
    buttons->addWidget(confirm_btn_);
    layout->addLayout(buttons);
    connect(previous_btn_, &QPushButton::clicked, this, &CancellationResultDialog::previous);
    connect(cancel_btn_, &QPushButton::clicked, this, &QDialog::reject);
    connect(confirm_btn_, &QPushButton::clicked, this, &CancellationResultDialog::confirm);

    QTimer::singleShot(0, this, &CancellationResultDialog::startRecognition);
}

CancellationResultDialog::~CancellationResultDialog() {
    // quit()+wait() 兜底：matchCancellation 不可中断，关窗时 GUI 等待
    // 识别线程自然结束（已知取舍：极端情况下有数秒卡顿）
    if (recognition_thread_ && recognition_thread_->isRunning()) {
        recognition_thread_->quit();
        recognition_thread_->wait();
    }
}

// Worker→QThread 标准模式（与 RecognitionResultDialog 相同）：
// worker.moveToThread 后由 started 触发 run()；finished/error 让线程 quit，
// thread finished 时 deleteLater worker；worker→dialog 信号跨线程自动队列连接
void CancellationResultDialog::startRecognition() {
    if (!service_) {
        onRecognitionError(QStringLiteral("识别服务未初始化"));
        return;
    }
    recognition_thread_ = new QThread(this);
    auto* worker = new CancellationWorker(taskId_, paths_, service_);
    worker->moveToThread(recognition_thread_);
    connect(recognition_thread_, &QThread::started, worker, &CancellationWorker::run);
    connect(worker, &CancellationWorker::finished, this, &CancellationResultDialog::onRecognitionFinished);
    connect(worker, &CancellationWorker::error, this, &CancellationResultDialog::onRecognitionError);
    connect(worker, &CancellationWorker::finished, recognition_thread_, &QThread::quit);
    connect(worker, &CancellationWorker::error, recognition_thread_, &QThread::quit);
    connect(recognition_thread_, &QThread::finished, worker, &QObject::deleteLater);
    recognition_thread_->start();
}

void CancellationResultDialog::onRecognitionFinished(const CancellationProcessResult& result) {
    result_ = result;
    recognize();
    loading_->setVisible(false);
    status_->setText(QStringLiteral("\u8bc6\u522b\u5b8c\u6210"));
    status_->setStyleSheet(QString("color: %1; font-size:%2px; font-weight: 600;")
                               .arg(theme::color(theme::SUCCESS))
                               .arg(theme::FS_CARD));
    table_->setEnabled(true);
    count_->setEnabled(true);
    previous_btn_->setEnabled(true);
    confirm_btn_->setEnabled(true);
}

void CancellationResultDialog::onRecognitionError(const QString& message) {
    loading_->setVisible(false);
    status_->setText(QStringLiteral("\u8bc6\u522b\u5931\u8d25"));
    QMessageBox::critical(this, QStringLiteral("\u9519\u8bef"), message);
    previous_btn_->setEnabled(true);
}

// 渲染匹配结果表。match.status 语义（与 RollCallService 约定一致）：
//   1=注销匹配（显示相似度，保留4位小数） 2=未登记 其他=未注销
// 相似度列仅 status==1 有意义；"注销人数"计数器自动取 status==1 的行数。
// 明细级人工修正（2026-12-22）：未注销行可"视为已注销"（source 改 MANUAL 留痕，
// registration_record_id 不动，Pad 明细仍按同一 personId 合并）；人工点掉的行可撤回。
void CancellationResultDialog::recognize() {
    int matched = 0;
    table_->setRowCount(0);
    for (size_t mi = 0; mi < result_.matches.size(); ++mi) {
        const auto& match = result_.matches[mi];
        const int row = table_->rowCount();
        table_->insertRow(row);
        table_->setCellWidget(row, 0, imageCell(match.registration_image, table_));
        table_->setCellWidget(row, 1, imageCell(match.cancellation_image, table_));
        QString note;
        if (match.status == 1)
            note = match.source == "MANUAL" ? QStringLiteral("已注销(人工)") : QStringLiteral("已匹配");
        else if (match.status == 2)
            note = QStringLiteral("新增人员");
        else
            note = match.source == "MANUAL" ? QStringLiteral("人工在册·未注销") : QStringLiteral("未匹配");
        if (!match.person_name.empty())
            note += QStringLiteral(" %1").arg(QString::fromUtf8(match.person_name.c_str()));
        table_->setItem(row, 2, new QTableWidgetItem(note));
        table_->setItem(row, 3, new QTableWidgetItem(
            match.status == 1 && match.source != "MANUAL" ? QString::number(match.similarity, 'f', 4) : QStringLiteral("-")));
        if (match.status == 0) {
            auto* btn = new QPushButton(QStringLiteral("视为已注销"), table_);
            btn->setMinimumHeight(48);
            btn->setStyleSheet(theme::miniButton(theme::ACCENT));
            connect(btn, &QPushButton::clicked, this, [this, mi]() {
                if (mi >= result_.matches.size()) return;
                result_.matches[mi].status = 1;
                result_.matches[mi].source = "MANUAL";
                recognize();
            });
            table_->setCellWidget(row, 4, btn);
        } else if (match.status == 1 && match.source == "MANUAL") {
            auto* btn = new QPushButton(QStringLiteral("撤回"), table_);
            btn->setMinimumHeight(48);
            btn->setStyleSheet(theme::miniButton(theme::FIELD));
            connect(btn, &QPushButton::clicked, this, [this, mi]() {
                if (mi >= result_.matches.size()) return;
                result_.matches[mi].status = 0;
                recognize();
            });
            table_->setCellWidget(row, 4, btn);
        }
        table_->setRowHeight(row, 210);
        if (match.status == 1) ++matched;
    }
    count_->setValue(matched);
}

void CancellationResultDialog::previous() {
    done(3);
}

// 确认注销：按识别到的匹配人数更新任务，并落库全部匹配记录；
// 服务层失败（DB/文件异常）时弹错并保持对话框，不静默丢数据
void CancellationResultDialog::confirm() {
    if (service_ && service_->confirmCancellation(taskId_, count_->value(), result_, true))
        accept();
    else
        QMessageBox::critical(this, QStringLiteral("\u9519\u8bef"), QStringLiteral("工后清点保存失败"));
}

// CancellationWorker 的 Q_OBJECT 元对象代码必须由尾部 moc include 提供，
// 删除本行会导致 vtable 链接错误
#include "cancellation_result_dialog.moc"
