/*
识别结果对话框（文件：recognition_result_dialog.cpp，实现 RecognitionResultDialog），
处理登记照片的人脸识别：
后台线程：调用 service_->processPhotos() 进行 NPU 人脸检测和特征提取
结果表格：
第一列：后处理图片（绘制人脸框，重复人脸用黄色虚线框标记）
第二列：不重复人数（大号数字）
编辑人数：可手动修改总人数（切换 spinbox）
上一步：返回照片选择界面重新拍照
确认：保存结果到数据库，写入人脸特征和图片路径
*/
#include "qt_image_utils.h"
#include "recognition_result_dialog.h"
#include "count_gallery.h"
#include "theme.h"
#include "qthelper.h"
#include <QHeaderView>
#include <QGroupBox>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressDialog>
#include <QFileInfo>
#include <QDebug>
#include <QApplication>
#include <QTimer>
#include <QDateTime>
#include <QPainter>
#include <QPen>
#include <set>
#include <QMetaType>

/**
 * @class RecognitionWorker
 * @brief 登记识别执行体：在工作线程同步跑 processPhotos()
 *        （NPU 人脸检测 + 特征提取 + 跨照片去重 + 后处理图落盘），
 *        仅经 finished/error 信号回报，不触碰任何控件。
 * @note 持 service_ 的 shared_ptr：即使对话框先销毁，服务对象也存活到
 *       run() 结束，识别线程不会持有悬垂引用。异常全部在此拦截转消息。
 */
class RecognitionWorker : public QObject {
    Q_OBJECT
public:
    RecognitionWorker(int task_id, QStringList paths, std::shared_ptr<RollCallService> service)
        : task_id_(task_id), paths_(std::move(paths)), service_(std::move(service)) {}
public slots:
    void run() {
        try {
            std::vector<std::string> paths;
            for (const auto& path : paths_) paths.push_back(path.toStdString());
            emit finished(service_->processPhotos(task_id_, paths));
        } catch (const std::exception& e) { emit error(QString::fromUtf8(e.what())); }
          catch (...) { emit error(QStringLiteral("未知异常")); }
    }
signals:
    void finished(const TaskProcessResult& result);
    void error(const QString& message);
private:
    int task_id_; QStringList paths_; std::shared_ptr<RollCallService> service_;
};

// 构造：先注册元类型（跨线程信号携带 TaskProcessResult 的前提），
// 再搭 UI；识别用 singleShot(0) 推迟到事件循环后启动
RecognitionResultDialog::RecognitionResultDialog(int task_id,
                                                 const QStringList& photo_paths,
                                                 std::shared_ptr<RollCallService> service,
                                                 QWidget* parent)
    : QDialog(parent),
      task_id_(task_id),
      photo_paths_(photo_paths),
      service_(service),
      total_unique_count_(0),
      is_editing_count_(false),
      loading_bar_(nullptr), recognition_thread_(nullptr) {
    qRegisterMetaType<TaskProcessResult>("TaskProcessResult");
    setupUI();
    // Defer recognition until the dialog has entered the event loop. This
    // lets the result window paint its loading state before NPU processing.
    QTimer::singleShot(0, this, &RecognitionResultDialog::startRecognition);
}

RecognitionResultDialog::~RecognitionResultDialog() {
    // quit()+wait()：processPhotos 不可中断，识别中关窗会等待其自然结束
    // （已知取舍：极端情况下 GUI 有数秒卡顿，勿改为 detach/terminate）
    if (recognition_thread_ && recognition_thread_->isRunning()) {
        recognition_thread_->quit();
        recognition_thread_->wait();
    }
}

void RecognitionResultDialog::setupUI() {
    setWindowTitle("工前人员清点");
    setProperty("countScreen",true);
    setStyleSheet(QString("QDialog { background: %1; }").arg(theme::color(theme::BG)));
    
    auto* main_layout = new QVBoxLayout(this);
    main_layout->setContentsMargins(24, 24, 24, 24);
    main_layout->setSpacing(20);
    
    // 标题和总人
    auto* header_layout = new QHBoxLayout();
    
    auto* title = new QLabel("人脸识别结果", this);
    QFont title_font;
    title_font.setPixelSize(28);
    title_font.setBold(true);
    title->setFont(title_font);
    title->setStyleSheet(QString("color: %1;").arg(theme::color(theme::TEXT)));
    header_layout->addWidget(title);
    
    header_layout->addStretch();
    
    total_count_label_ = new QLabel("总人数", this);
    QFont count_font;
    count_font.setPixelSize(26);
    count_font.setBold(true);
    total_count_label_->setFont(count_font);
    total_count_label_->setStyleSheet(QString("color: %1; padding: 12px 24px; background: %2; border-radius: 12px;")
                                          .arg(theme::color(theme::SUCCESS), theme::color(theme::PANEL)));
    header_layout->addWidget(total_count_label_);

    loading_bar_ = new QProgressBar(this);
    loading_bar_->setRange(0, 0);
    loading_bar_->setFixedWidth(180);
    loading_bar_->setTextVisible(false);
    loading_bar_->setStyleSheet(QString("QProgressBar { background: %1; border: 1px solid %2; border-radius: 5px; height: 10px; } QProgressBar::chunk { background: %3; }")
                                    .arg(theme::color(theme::PANEL), theme::color(theme::HOVER), theme::color(theme::ACCENT)));
    loading_bar_->setVisible(false);
    header_layout->addWidget(loading_bar_);
    
    count_spinbox_ = new QSpinBox(this);
    count_spinbox_->setMinimum(0);
    count_spinbox_->setMaximum(10000);
    count_spinbox_->setMinimumHeight(48);
    count_spinbox_->setVisible(false);
    count_spinbox_->setStyleSheet(QString(
        "QSpinBox {"
        "  background: %1;"
        "  color: %2;"
        "  border: 2px solid %3;"
        "  border-radius: 8px;"
        "  padding: 8px 16px;"
        "  font-size:%4px;"
        "  font-weight: 700;"
        "}")
        .arg(theme::color(theme::PANEL), theme::color(theme::TEXT), theme::color(theme::ACCENT))
        .arg(theme::FS_CARD));
    header_layout->addWidget(count_spinbox_);
    
    edit_count_btn_ = new QPushButton("编辑人数", this);
    edit_count_btn_->setMinimumSize(120, 48);
    edit_count_btn_->setStyleSheet(QString(
        "QPushButton {"
        "  background: %1;"
        "  color: %2;"
        "  border: none;"
        "  border-radius: 999px;"
        "  padding: 0 24px;"
        "  font-size:%3px;"
        "  font-weight: 600;"
        "}"
        "QPushButton:hover { background: %4; }")
        .arg(theme::color(theme::HOVER), theme::color(theme::WARNING))
        .arg(theme::FS_CARD)
        .arg(theme::color(theme::BORDER)));
    connect(edit_count_btn_, &QPushButton::clicked, this, &RecognitionResultDialog::onEditTotalCount);
    header_layout->addWidget(edit_count_btn_);
    // v1 以实际身份集合为准，不能只改总数而不改人脸记录。
    edit_count_btn_->hide();
    
    main_layout->addLayout(header_layout);
    
    // 结果表格
    result_table_ = new QTableWidget(this);
    result_table_->setColumnCount(2);
    result_table_->setHorizontalHeaderLabels({"人员照片", "去重人数"});
    result_table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    result_table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Fixed);
    result_table_->setColumnWidth(1, 172);
    result_table_->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft);
    result_table_->verticalHeader()->setVisible(false);
    result_table_->setSelectionMode(QAbstractItemView::NoSelection);
    result_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    result_table_->setShowGrid(false);
    result_table_->verticalHeader()->setDefaultSectionSize(400);
    result_table_->setStyleSheet(QString(
        "QTableWidget {"
        "  background: %1;"
        "  border: 2px solid %2;"
        "  border-radius: 12px;"
        "  gridline-color: %2;"
        "  color: %3;"
        "}"
        "QTableWidget::item {"
        "  padding: 16px;"
        "  border-bottom: 1px solid %2;"
        "}"
        "QHeaderView::section {"
        "  background: %4;"
        "  color: %5;"
        "  padding: 16px;"
        "  border: none;"
        "  border-bottom: 2px solid %6;"
        "  font-size:%7px;"
        "  font-weight: 600;"
        "}")
        .arg(theme::color(theme::FIELD), theme::color(theme::BORDER), theme::color(theme::TEXT), theme::color(theme::PANEL))
        .arg(theme::color(theme::TEXT_MUTED), theme::color(theme::ACCENT))
        .arg(theme::FS_CARD));
    main_layout->addWidget(result_table_, 1);

    // ── 人员名单：AI 唯一脸 + 人工补录，逐行可删错/移除（明细级修正） ──
    auto* roster_box = new QGroupBox("人员名单", this);
    // margin-top 必须容得下标题字号，否则组名左上角被裁（离屏渲染实测踩过）
    roster_box->setStyleSheet(QString(
        "QGroupBox { color:%1; font-size:%2px; font-weight:600; border:2px solid %3; border-radius:12px; margin-top:%4px; }"
        "QGroupBox::title { subcontrol-origin: margin; subcontrol-position: top left; left:14px; }")
        .arg(theme::color(theme::TEXT)).arg(theme::FS_CARD).arg(theme::color(theme::BORDER))
        .arg(theme::FS_CARD + 10));
    auto* roster_lay = new QVBoxLayout(roster_box);
    roster_table_ = new QTableWidget(0, 4, roster_box);
    roster_table_->setHorizontalHeaderLabels({"头像", "状态", "来源", "操作"});
    roster_table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    roster_table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    roster_table_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    roster_table_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    roster_table_->verticalHeader()->setVisible(false);
    roster_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    roster_table_->setSelectionMode(QAbstractItemView::NoSelection);
    roster_table_->setMaximumHeight(320);
    roster_lay->addWidget(roster_table_);
    auto* roster_btns = new QHBoxLayout;
    auto* manualLab = new QLabel("人工补录人数", roster_box);
    manualLab->setStyleSheet(QString("color:%1; font-size:%2px; font-weight:600;")
                                 .arg(theme::color(theme::TEXT)).arg(theme::FS_CARD));
    manual_spin_ = new QSpinBox(roster_box);
    manual_spin_->setRange(0, 999);
    manual_spin_->setValue(0);
    manual_spin_->setMinimumSize(160, 52);
    manual_spin_->setStyleSheet(QString(
        "QSpinBox { background:%1; color:%2; border:2px solid %3; border-radius:10px;"
        " font-size:%4px; font-weight:700; }")
        .arg(theme::color(theme::FIELD), theme::color(theme::TEXT), theme::color(theme::BORDER))
        .arg(theme::FS_CARD));
    connect(manual_spin_, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int v) {
        manual_count_ = v;
        refreshCountLabel();
        buildRoster();
    });
    roster_btns->addStretch();
    roster_btns->addWidget(manualLab);
    roster_btns->addWidget(manual_spin_);
    roster_lay->addLayout(roster_btns);
    main_layout->addWidget(roster_box);
    
    // 底部按钮
    auto* bottom_layout = new QHBoxLayout();
    bottom_layout->setSpacing(12);
    bottom_layout->addStretch();
    
    prev_btn_=new QPushButton(tr("‹  返回"),this);
    prev_btn_->setStyleSheet(theme::miniButton(theme::FIELD));
    connect(prev_btn_,&QPushButton::clicked,this,&RecognitionResultDialog::onPrevious);
    header_layout->insertWidget(0,prev_btn_);
    cancel_btn_ = new QPushButton("取消", this);
    cancel_btn_->setMinimumSize(120, 48);
    cancel_btn_->setStyleSheet(prev_btn_->styleSheet());
    connect(cancel_btn_, &QPushButton::clicked, this, &RecognitionResultDialog::onCancel);

    confirm_btn_ = new QPushButton("确认", this);
    confirm_btn_->setMinimumSize(140, 48);
    confirm_btn_->setStyleSheet(QString(
        "QPushButton {"
        "  background: %1;"
        "  color: %2;"
        "  border: none;"
        "  border-radius: 999px;"
        "  padding: 0 32px;"
        "  font-size:%3px;"
        "  font-weight: 700;"
        "}"
        "QPushButton:hover { background: %4; }"
        "QPushButton:pressed { background: %1; }")
        .arg(theme::color(theme::SUCCESS), theme::color(theme::BG))
        .arg(theme::FS_CARD)
        .arg(theme::color(theme::SUCCESS)));
    connect(confirm_btn_, &QPushButton::clicked, this, &RecognitionResultDialog::onConfirm);
    bottom_layout->addWidget(cancel_btn_);
    bottom_layout->addWidget(confirm_btn_);
    main_layout->addLayout(bottom_layout);
}

/**
 * @brief 启动识别后台线程（Worker→QThread 标准模式）
 *
 * 顺序：new QThread(this) → worker.moveToThread → started 触发 run()，
 * finished/error 连回本对话框槽（跨线程自动队列连接，槽内操作控件安全），
 * 同时连到线程 quit；线程 finished 后 deleteLater worker，闭环无泄漏。
 * 启动前把表格/按钮全部禁用并显示忙碌条，防止识别中用户重复操作。
 */
void RecognitionResultDialog::startRecognition() {
    if (!service_) {
        QMessageBox::critical(this, QString::fromUtf8("错误"), QString::fromUtf8("点名服务未初始化"));
        reject();
        return;
    }
    // Paint the result dialog first so the user sees a loading state while
    // the synchronous NPU process runs.
    total_count_label_->setText("正在识别...");
    loading_bar_->setVisible(true);
    result_table_->setEnabled(false);
    prev_btn_->setEnabled(false);
    cancel_btn_->setEnabled(false);
    confirm_btn_->setEnabled(false);
    recognition_thread_ = new QThread(this);
    auto* worker = new RecognitionWorker(task_id_, photo_paths_, service_);
    worker->moveToThread(recognition_thread_);
    connect(recognition_thread_, &QThread::started, worker, &RecognitionWorker::run);
    connect(worker, &RecognitionWorker::finished, this, &RecognitionResultDialog::onRecognitionFinished);
    connect(worker, &RecognitionWorker::error, this, &RecognitionResultDialog::onRecognitionError);
    connect(worker, &RecognitionWorker::finished, recognition_thread_, &QThread::quit);
    connect(worker, &RecognitionWorker::error, recognition_thread_, &QThread::quit);
    connect(recognition_thread_, &QThread::finished, worker, &QObject::deleteLater);
    recognition_thread_->start();
}

void RecognitionResultDialog::onRecognitionFinished(const TaskProcessResult& result) {
    result_ = result;
    excluded_keys_.clear();
    manual_count_ = 0;
    {   // 步进复位不能触发 valueChanged 回调重入 buildRoster
        QSignalBlocker blocker(manual_spin_);
        manual_spin_->setValue(0);
    }

    // 计算总人数
    total_unique_count_ = result_.total_unique_count;
    refreshCountLabel();
    loading_bar_->setVisible(false);
    result_table_->setEnabled(true);
    roster_table_->setEnabled(true);
    manual_spin_->setEnabled(true);
    prev_btn_->setEnabled(true);
    cancel_btn_->setEnabled(true);
    confirm_btn_->setEnabled(true);
    
    // 显示结果
    displayResults();
    buildRoster();
}

void RecognitionResultDialog::onRecognitionError(const QString& message) {
    loading_bar_->setVisible(false);
    total_count_label_->setText("识别失败");
    prev_btn_->setEnabled(true); cancel_btn_->setEnabled(true);
    QMessageBox::critical(this, "识别失败", message);
}

// 每行展示带框原图、去重人脸及本张新增人数。
void RecognitionResultDialog::displayResults() {
    qDebug() << "[rollcall-ui] displayResults begin photos=" << result_.photos.size();
    result_table_->setRowCount(0);
    
    for (size_t i = 0; i < result_.photos.size(); ++i) {
        const auto& photo = result_.photos[i];
        
        qDebug() << "[rollcall-ui] display photo" << i << "faces=" << photo.faces.size();
        int row = result_table_->rowCount();
        result_table_->insertRow(row);
        
        auto *gallery=new CountGallery;
        QStringList faces;
        for (const auto &path:photo.face_image_paths)
            if (!path.empty()) faces<<QString::fromStdString(path);
        const auto &image=photo.processed_path.empty()?photo.original_path:photo.processed_path;
        gallery->setImages({QString::fromStdString(image)},faces);
        result_table_->setCellWidget(row,0,gallery);
        result_table_->setRowHeight(row,qMax(272,result_table_->viewport()->height()-2));

        // 第二列：不重复人数
        auto* count_widget = new QWidget();
        auto* count_layout = new QVBoxLayout(count_widget);
        count_layout->setAlignment(Qt::AlignCenter);
        
        auto* count_label = new QLabel(QString::number(photo.unique_count), count_widget);
        QFont count_font;
        count_font.setPixelSize(44);
        count_font.setBold(true);
        count_label->setFont(count_font);
        count_label->setAlignment(Qt::AlignCenter);
        count_label->setStyleSheet(QString("color: %1;").arg(theme::color(theme::ACCENT)));
        count_layout->addWidget(count_label);
        
        result_table_->setCellWidget(row, 1, count_widget);
    }
}

int RecognitionResultDialog::effectiveCount() const {
    int n = 0;
    for (size_t pi = 0; pi < result_.photos.size(); ++pi) {
        for (const auto& face : result_.photos[pi].faces) {
            if (face.is_duplicate) continue;
            if (excluded_keys_.count({static_cast<int>(pi), face.similar_to_index})) continue;
            ++n;
        }
    }
    return n + manual_count_;
}

void RecognitionResultDialog::refreshCountLabel() {
    total_unique_count_ = effectiveCount();
    total_count_label_->setText(QString("总人数 %1").arg(total_unique_count_));
}

// 名单表：AI 唯一脸一行一个（裁剪小图 + 排除/恢复）；人工补录是匿名计数行。
// 排除只影响计数与后续比对，AI 原始行仍随批次落库留痕（excluded=1）。
void RecognitionResultDialog::buildRoster() {
    roster_table_->setRowCount(0);
    for (size_t pi = 0; pi < result_.photos.size(); ++pi) {
        const auto& photo = result_.photos[pi];
        for (const auto& face : photo.faces) {
            if (face.is_duplicate) continue;
            const int key = face.similar_to_index;
            const bool excluded = excluded_keys_.count({static_cast<int>(pi), key}) > 0;
            const int row = roster_table_->rowCount();
            roster_table_->insertRow(row);

            auto* thumb = new QLabel;
            thumb->setFixedSize(84, 84);
            thumb->setAlignment(Qt::AlignCenter);
            thumb->setStyleSheet(QString("background:%1; border-radius:8px;").arg(theme::color(theme::FIELD)));
            const QString imgPath = key >= 0 && static_cast<size_t>(key) < photo.face_image_paths.size()
                ? QString::fromStdString(photo.face_image_paths[key]) : QString();
            const QPixmap pix = imgPath.isEmpty() ? QPixmap() : loadPixmapSafe(imgPath);
            if (!pix.isNull())
                thumb->setPixmap(pix.scaled(thumb->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation));
            else
                thumb->setText(excluded ? "×" : "脸");
            if (excluded)
                thumb->setStyleSheet(thumb->styleSheet() + "color:" + theme::color(theme::DANGER) + ";");
            roster_table_->setCellWidget(row, 0, thumb);

            auto* state = new QTableWidgetItem(excluded ? "已排除" : "在册");
            auto* src = new QTableWidgetItem("AI");
            state->setTextAlignment(Qt::AlignCenter);
            src->setTextAlignment(Qt::AlignCenter);
            roster_table_->setItem(row, 1, state);
            roster_table_->setItem(row, 2, src);

            auto* btn = new QPushButton(excluded ? "恢复" : "排除");
            btn->setMinimumHeight(48);
            btn->setStyleSheet(theme::miniButton(excluded ? theme::SUCCESS : theme::WARNING));
            connect(btn, &QPushButton::clicked, this, [this, pi, key]() {
                const std::pair<int,int> k{static_cast<int>(pi), key};
                if (excluded_keys_.count(k)) excluded_keys_.erase(k);
                else excluded_keys_.insert(k);
                refreshCountLabel();
                buildRoster();
            });
            roster_table_->setCellWidget(row, 3, btn);
            roster_table_->setRowHeight(row, 96);
        }
    }
    for (int mi = 0; mi < manual_count_; ++mi) {
        const int row = roster_table_->rowCount();
        roster_table_->insertRow(row);
        auto* thumb = new QLabel("人工");
        thumb->setFixedSize(84, 84);
        thumb->setAlignment(Qt::AlignCenter);
        thumb->setStyleSheet(QString("background:%1; border-radius:8px; color:%2;")
                                 .arg(theme::color(theme::FIELD), theme::color(theme::TEXT_MUTED)));
        roster_table_->setCellWidget(row, 0, thumb);
        auto* state = new QTableWidgetItem("在册");
        auto* src = new QTableWidgetItem("人工");
        state->setTextAlignment(Qt::AlignCenter);
        src->setTextAlignment(Qt::AlignCenter);
        roster_table_->setItem(row, 1, state);
        roster_table_->setItem(row, 2, src);
        roster_table_->setRowHeight(row, 96);
    }
}

/**
 * @brief 在图片上二次绘制人脸框（绿色实线=不重复，橙黄虚线=重复，线宽 8）
 * @warning ⚠ 遗留死代码警示：全工程无调用点。后处理图的人脸框已由
 *          RollCallService 在落盘 processed_path 时绘制完成，UI 侧重绘方案
 *          已废弃（同时规避板端 JPEG 解码限制）。清理前勿当作缺失功能重接；
 *          配套声明 drawFaceBoxes() 更是只声明未实现（调用即链接失败）。
 */
QPixmap RecognitionResultDialog::drawBoxesOnImage(const QString& image_path,
                                                  const std::vector<ProcessedFace>& faces,
                                                  bool is_first_image,
                                                  const std::set<int>& duplicate_indices) {
    QPixmap pixmap = loadPixmapSafe(image_path);
    if (pixmap.isNull()) {
        return QPixmap();
    }
    
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    
    for (size_t i = 0; i < faces.size(); ++i) {
        const auto& face = faces[i];
        
        // 确定颜色和样
        QColor box_color;
        Qt::PenStyle pen_style;
        int pen_width;
        
        if (is_first_image) {
            // 第一张图：所有框都是绿色实线
            box_color = QColor(110, 231, 183);  // theme::SUCCESS 色族
            pen_style = Qt::SolidLine;
            pen_width = 8;
        } else {
            if (duplicate_indices.find(i) != duplicate_indices.end()) {
                // 重复人脸：黄色虚
                box_color = QColor(233, 165, 104);  // theme::WARNING 色族
                pen_style = Qt::DashLine;
                pen_width = 8;
            } else {
                // 不重复人脸：绿色实线
                box_color = QColor(110, 231, 183);  // theme::SUCCESS 色族
                pen_style = Qt::SolidLine;
                pen_width = 8;
            }
        }
        
        QPen pen(box_color, pen_width, pen_style);
        painter.setPen(pen);
        
        // 绘制矩形
        // ProcessedFace stores the detection box as cv::Rect (x, y, width, height).
        const cv::Rect &r = face.rect;
        painter.drawRect(QRectF(r.x, r.y, r.width, r.height));
        
        // 绘制人脸编号标签（可选）
        if (!is_first_image && duplicate_indices.find(i) == duplicate_indices.end()) {
            painter.fillRect(QRectF(r.x, r.y - 30, 80, 30), box_color);
            painter.setPen(QColor(5, 7, 12));  // theme::BG 同族深色
            QFont font;
            font.setPixelSize(20);
            font.setBold(true);
            painter.setFont(font);
            painter.drawText(QRectF(r.x, r.y - 30, 80, 30),
                           Qt::AlignCenter,
                           QString("编号:%1").arg(face.similar_to_index + 1));
        }
    }
    
    painter.end();
    return pixmap;
}

void RecognitionResultDialog::onEditTotalCount() {
    // 就地编辑：总人数 label 与 spinbox(0~10000) 互斥显隐，
    // 保存时写回 total_unique_count_ 与 result_，确认落库以人工值为准
    if (is_editing_count_) {
        // 保存编辑
        total_unique_count_ = count_spinbox_->value();
        total_count_label_->setText(QString("总人数 %1").arg(total_unique_count_));
        total_count_label_->setVisible(true);
        count_spinbox_->setVisible(false);
        edit_count_btn_->setText("编辑人数");
        is_editing_count_ = false;
        
        result_.total_unique_count = total_unique_count_;
    } else {
        // 开始编
        count_spinbox_->setValue(total_unique_count_);
        total_count_label_->setVisible(false);
        count_spinbox_->setVisible(true);
        edit_count_btn_->setText("保存");
        is_editing_count_ = true;
    }
}

void RecognitionResultDialog::onPrevious() {
    done(3);  // 返回照片选择界面
}

void RecognitionResultDialog::onCancel() {
    // 取消=删任务：确认后由服务层连库带文件删除，done(2) 为自定义返回码，
    // 外层 RollCallWidget 识别到 2 只提示"任务已取消"，不再重复 deleteTask
    if (QtHelper::askConfirm(this, QStringLiteral("确认取消"),
                             QStringLiteral("取消本次人员清点？已确认的历史记录会保留。"))
        == QMessageBox::Ok) {
        // 删除任务
        if (service_->deleteTask(task_id_)) {
            done(2);  // 自定义返回码表示取消任务
        }
    }
}

void RecognitionResultDialog::onConfirm() {
    // 把名单页的删错/补录折算回 result_（服务层按明细重算有效人数），
    // 保存失败保持对话框可重试，成功才 accept 并广播 taskConfirmed
    for (size_t pi = 0; pi < result_.photos.size(); ++pi) {
        for (auto& face : result_.photos[pi].faces) {
            if (face.is_duplicate) continue;
            face.excluded = excluded_keys_.count({static_cast<int>(pi), face.similar_to_index}) > 0;
        }
    }
    result_.manual.clear();
    for (int i = 0; i < manual_count_; ++i)
        result_.manual.push_back({"", ""});   // 匿名补录：只进人数与明细行
    result_.total_unique_count = effectiveCount();
    if (!service_->saveTaskResult(result_)) {
        QMessageBox::critical(this, "错误", "保存失败");
        return;
    }
    
    emit taskConfirmed(task_id_);
    accept();
}

// RecognitionWorker 定义在本 .cpp 且带 Q_OBJECT，尾部必须包含 AUTOMOC
// 生成的元对象实现，否则 vtable/静态元对象符号链接失败（勿删除）
#include "recognition_result_dialog.moc"



