// ============================================================================
// alarm_detail_dialog.cpp - 单条报警详情框实现
// ============================================================================
//
// 抓拍与回放共享一行，底部操作固定，长表单可独立触摸滚动。
#include "ConfigManager.h"
#include "alarm_dao.h"
#include <QTimer>
#include <QPainter>
#include <QDateTime>
#include "alarm_detail_dialog.h"
#include "alarm_labels.h"
#include "capture_dialog.h"
#include "construction_session.h"
#include "ffmpeg_video_decoder.h"
#include "gl_video_widget.h"
#include "qt_image_utils.h"
#include "qthelper.h"
#include "runtime_paths.h"
#include "theme.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QGridLayout>
#include <QFormLayout>
#include <QStackedLayout>
#include <QScrollArea>
#include <QEvent>
#include <QMessageBox>
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QHash>
#include <QPixmap>
#include <QScreen>
#include <QGuiApplication>
#include <QVector>
#include <QButtonGroup>
#include <QRadioButton>
#include <QLineEdit>
#include <QCloseEvent>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>

// 只读进度条。报警位置由文件内的实际偏移决定，老文件不猜时间。
class ClipTimeline final : public QWidget
{
public:
    ClipTimeline() { setFixedHeight(42); }
    void setTimes(qint64 position, qint64 duration, qint64 alarm) {
        position_ = position;
        duration_ = duration;
        alarm_ = alarm;
        update();
    }
    void finish() { position_ = duration_; update(); }
protected:
    void paintEvent(QPaintEvent *) override {
        if (duration_ <= 0) return;
        QPainter p(this);
        const QString time = QString("%1 / %2 秒").arg(position_ / 1000.0, 0, 'f', 1)
                                                 .arg(duration_ / 1000.0, 0, 'f', 1);
        const int length = qMax(1, width() - p.fontMetrics().horizontalAdvance(time) - 24);
        const auto x = [=](qint64 t) { return int(qBound<qint64>(0, t, duration_) * length / duration_); };
        p.fillRect(3, 17, length, 8, QColor(theme::color(theme::BORDER)));
        p.fillRect(3, 17, x(position_), 8, QColor(theme::color(theme::ACCENT)));
        if (alarm_ >= 0)
            p.fillRect(x(alarm_), 4, 6, 34, QColor(theme::color(theme::DANGER)));
        p.setPen(QColor(theme::color(theme::TEXT)));
        p.drawText(rect(), Qt::AlignRight | Qt::AlignVCenter, time);
    }
private:
    qint64 position_ = 0, duration_ = 0, alarm_ = -1;
};

namespace {

// v1 §4.2 的两条上限，Pad 提交路径（pad_http_alarms.cpp）用的是同一对数：
// 本机也能拍 6 张、单张随大小的话，同一条报警在两端就变成两套规则了。
constexpr int kMaxDisposePhotos = 5;
constexpr qint64 kMaxDisposePhotoBytes = 5LL * 1024 * 1024;

/// 媒体根的绝对路径：Pad 出证据地址、片段落盘、整改照片共用这一棵树
QString mediaRootAbs()
{
    return QFileInfo(RuntimePaths::alarmsDir()).absoluteFilePath();
}

/// alarmId 能不能拿来拼路径。库里那列是本机生成的 32 位十六进制 UUID，但历史/联调数据
/// 可能有别的写法，所以判据与 Pad 那条 POST /api/alarms/{id}/dispose 完全一致
/// （[A-Za-z0-9_-]{1,64}）：**两端不同步就等于留了一扇只有本机没有的门**——
/// 详情框把 id 直接拼进照片目录，一个带 ../ 的 id 就能把照片写到媒体根外面去。
bool isSafeAlarmIdForPath(const QString &id)
{
    static const QRegularExpression re(QStringLiteral("^[A-Za-z0-9_-]{1,64}$"));
    return id.size() <= 64 && re.match(id).hasMatch();
}

/// dispose_photo 那列里已有几张照片。老行可能是**单张裸路径**（这一列最初的口径就是
/// 单张），所以两种形状都认，判据与 pad_wire::disposeObjectOf 同一句（看首字符，不 try-parse）。
int disposePhotoCountFromJson(const QString &stored)
{
    const QString text = stored.trimmed();
    if (text.isEmpty())
        return 0;
    if (text.startsWith(QLatin1Char('['))) {
        const QJsonDocument doc = QJsonDocument::fromJson(text.toUtf8());
        return doc.isArray() ? doc.array().size() : 0;
    }
    return 1;
}

}  // namespace

AlarmDetailDialog::AlarmDetailDialog(const AlarmRecord &alarm, QWidget *parent)
    : QDialog(parent), alarm_(alarm)
{
    setupUi();
    loadScreenshot();
    if (snapshot_.isNull() && !alarm_.imagePath.isEmpty()) {
        auto *retry = new QTimer(this);
        connect(retry, &QTimer::timeout, this, [this, retry, remaining = 10]() mutable {
            loadScreenshot();
            if (!snapshot_.isNull() || --remaining == 0) retry->stop();
        });
        retry->start(300);
    }
}

// 播放线程必须在这里停：~QDialog 的函数体跑完才轮到对象树析构子控件，
// 反过来（先析构 GL 控件、解码线程还在发帧）就是回调打到已经不存在的窗口上。
AlarmDetailDialog::~AlarmDetailDialog()
{
    // 播放中关框：先停线程（join 之后不会再发 frameReady），再收对象。
    // 顺序反过来就是回调打到正在析构的 GL 控件上。
    stopClipPlayback();
}

// 版面装配。几处不能照字面"简化"的写法：
//   · 尺寸按父窗所在屏取（见下面注释），不用 primaryScreen；
void AlarmDetailDialog::setupUi()
{
    setWindowTitle("报警详情");
    setStyleSheet(QString("QDialog {background:%1; color:%2;}").arg(
        theme::color(theme::PANEL), theme::color(theme::TEXT)));
    // 与所属主窗同屏，放大时仅切换同一窗口中的可见列，保留 GL 上下文。
    setProperty("idgeTouchDialogCompact", true);
    const auto *host = parentWidget() ? parentWidget()->window() : nullptr;
    const QRect area = host ? host->geometry() : QGuiApplication::primaryScreen()->geometry();
    setGeometry(area);
    if (host && host->isFullScreen()) setWindowState(Qt::WindowFullScreen);

    QVBoxLayout *mainLay = new QVBoxLayout(this);
    mainLay->setContentsMargins(16, 16, 16, 12);
    mainLay->setSpacing(12);

    // ── 左右布局：左侧证据（抓拍 + 片段），右侧信息/处置 ────────────────────
    // 右列套 QScrollArea（审计 P2-6）：900x720 只是下限，板端 10 寸屏 + 全局
    // 20px 字号下"基础+施工+处置表单+按钮"可能超出一屏，无滚动就是裁切。
    // 内容不足一屏时拉伸填充视口，观感与未套滚动区前一致。
    QHBoxLayout *contentRow = new QHBoxLayout();
    contentRow->setSpacing(16);

    photoColumn_ = new QWidget;
    movieColumn_ = new QWidget;
    contentRow->addWidget(photoColumn_, 1);
    contentRow->addWidget(movieColumn_, 1);
    auto *photo = new QVBoxLayout(photoColumn_);
    auto *movie = new QVBoxLayout(movieColumn_);
    photo->setContentsMargins(0, 0, 0, 0);
    movie->setContentsMargins(0, 0, 0, 0);
    photo->addWidget(new QLabel("报警抓拍"));
    movie->addWidget(new QLabel("报警视频"));
    imageLabel_ = new QLabel();
    imageLabel_->setMinimumSize(360, 220);
    imageLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    imageLabel_->setStyleSheet(QString("background: %1; border: 1px solid %2; border-radius: 4px;")
                                   .arg(theme::color(theme::BG), theme::color(theme::BORDER)));
    imageLabel_->setAlignment(Qt::AlignCenter);
    imageLabel_->setText("无截图");
    imageLabel_->installEventFilter(this);
    photo->addWidget(imageLabel_, 1);
    zoomPhoto_ = new QPushButton("放大查看");
    zoomPhoto_->setEnabled(false);
    zoomPhoto_->setStyleSheet(theme::mainButton(theme::FIELD));
    connect(zoomPhoto_, &QPushButton::clicked, this, [this] { focusMedia(photoColumn_); });
    photo->addWidget(zoomPhoto_);
    setupVideoPane(movie);
    mainLay->addLayout(contentRow, 3);

    QWidget *infoPanel = new QWidget(this);
    infoPanel->setObjectName(QStringLiteral("alarmInfoPanel"));
    infoPanel->setMinimumWidth(420);
    QVBoxLayout *infoPanelLay = new QVBoxLayout(infoPanel);
    infoPanelLay->setContentsMargins(0, 0, 0, 0);
    infoPanelLay->setSpacing(8);

    // ── 信息区：基础五项 + 施工信息五项，够判误报即可 ─────────────────────────
    // 全量摊开（construction_info 最多近 20 行）会把截图挤没；只留三项又不够判误报。
    // 单列 QFormLayout：标签固定、值列占满剩余宽度并自动换行。
    // 旧版两列 QGridLayout 在窄窗口下把值列压到几十像素，只能截断。
    QString statusText;
    const char *statusColor = theme::WARNING;   // 未确认
    if (alarm_.status == QLatin1String("rectified")) {
        statusText = QString::fromUtf8("已确认");
        statusColor = theme::SUCCESS;
    } else if (alarm_.status == QLatin1String("disposed")) {
        statusText = QString::fromUtf8("已处置");
        statusColor = theme::INFO;
    } else if (alarm_.status == QLatin1String("false_alarm")) {
        statusText = QString::fromUtf8("误报");
        statusColor = theme::TEXT_MUTED;
    } else {
        statusText = QString::fromUtf8("未确认");
    }

    auto *summary = new QHBoxLayout;
    const auto event = alarm_.isFenceAlarm
        ? (alarm_.alarmType == "fence_out" ? QStringLiteral("人员离岗") : QStringLiteral("闯入禁区"))
        : alarm_labels::classNameZh(alarm_.className);
    auto *caption = new QLabel(QString("%1      摄像头 %2      %3")
        .arg(event).arg(alarm_.channel + 1).arg(QDateTime::fromString(alarm_.alarmTime, Qt::ISODate)
            .toString("yyyy-MM-dd HH:mm:ss")));
    caption->setStyleSheet(theme::text(theme::TEXT, theme::FS_CARD, true));
    summary->addWidget(caption);
    statusLabel_ = new QLabel(statusText);
    statusLabel_->setStyleSheet(theme::text(statusColor, theme::FS_BODY, true));
    summary->addSpacing(24);
    summary->addWidget(statusLabel_);
    summary->addStretch();
    infoPanelLay->addLayout(summary);
    setupDisposeArea(infoPanelLay);

    const QVector<session::ConstructionField> construction =
        session::ConstructionInfo::fieldsFromJson(alarm_.constructionJson);
    static const QStringList kKeepFields = {
        QStringLiteral("姓名"), QStringLiteral("人员工号"), QStringLiteral("作业内容"),
        QStringLiteral("车站"), QStringLiteral("计划时间")};
    QHash<QString, QString> byLabel;
    for (const session::ConstructionField &field : construction)
        byLabel.insert(field.label, field.value);
    QVector<session::ConstructionField> kept;
    for (const QString &label : kKeepFields) {
        if (byLabel.contains(label)) {
            session::ConstructionField field;
            field.label = label;
            field.value = byLabel.value(label);
            kept.append(field);
        }
    }
    if (!kept.isEmpty()) {
        QStringList lines;
        for (const auto &field : kept) lines << field.label + "  " + field.value;
        auto *context = new QLabel(lines.join("       "));
        context->setTextFormat(Qt::PlainText);
        context->setWordWrap(true);
        context->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_HINT));
        infoPanelLay->addWidget(context);
    }
    infoPanelLay->addStretch();
    actions_ = new QWidget;
    auto *buttons = new QHBoxLayout(actions_);
    buttons->setContentsMargins(0, 0, 0, 0);
    buttons->setSpacing(20);
    auto action = [this, buttons](QString text, const char *color, auto slot) {
        auto *button = new QPushButton(text);
        button->setMinimumWidth(180);
        button->setStyleSheet(theme::mainButton(color));
        connect(button, &QPushButton::clicked, this, slot);
        buttons->addWidget(button);
        return button;
    };
    if (disposeForm_) {
        auto *mark = action("标记误报", theme::FIELD, &AlarmDetailDialog::onMarkFalsePositive);
        mark->setStyleSheet(mark->styleSheet() + QString("QPushButton {border:2px solid %1; color:%1;}")
            .arg(theme::color(theme::DANGER)));
    }
    buttons->addStretch();
    action("关闭", theme::FIELD, &AlarmDetailDialog::reject);
    if (disposeForm_) {
        if (alarm_.status != "rectified")
            action("确认报警", theme::BTN_SECONDARY, &AlarmDetailDialog::onMarkNormal);
        action("提交处置", theme::ACCENT, &AlarmDetailDialog::onSubmitDispose);
    }
    QScrollArea *infoScroll = new QScrollArea(this);
    infoScroll->setWidgetResizable(true);
    infoScroll->setFrameShape(QFrame::NoFrame);
    infoScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    infoScroll->setStyleSheet(QStringLiteral("QScrollArea, QWidget#alarmInfoPanel { background: transparent; }"));
    infoScroll->setWidget(infoPanel);
    QtHelper::enableTouchScroll(infoScroll);
    details_ = infoScroll;
    mainLay->addWidget(details_, 2);
    mainLay->addWidget(actions_);
    for (auto *button : findChildren<QPushButton *>()) button->setAutoDefault(false);
}

// 读盘上的抓拍图。两个失败分支都只改文案、不打扰用户：
// 报警图片是按天/按容量清理的，"图没了"是常态而不是错误。
// snapshot_ 存的是原图，缩放交给 rescaleScreenshot（多次 resize 不重复读盘、不逐级劣化）。
//
// 【整幅没了先回退 sidecar】容量闸门只端大文件、保住 64x48 的 *_thumb.jpg
// （见 AlarmManager 的 pruneAlarmMedia），而报警行留 30 天 —— 中间这段窗口里
// "点开是空白"是假的：那天确实拍过。宁可先摆一张糊的一眼，也别让用户以为没取证。
// ⚠ 解码必须走 loadPixmapSafe，**不能**用 snapshot_.load(path) / QPixmap(path)：
//   板端 Qt 的 JPEG 插件与链进来的 libjpeg ABI 冲突，整幅解一张现场抓拍是**进程崩溃**
//   而不是返回失败（本轮实测：拿真 jpg 打开详情框，打完 "Wrong JPEG library version:
//   library is 62, caller expects 80" 就 core dump）。口径见 base/imaging/qt_image_utils.h
//   文件头与 video_alarm_widget.cpp 的缩略图那一处。这个框是岗位每天开几十次的入口，
//   之前一直没崩只是因为媒体按容量清理后大多走到"无截图"那条分支。
void AlarmDetailDialog::loadScreenshot()
{
    if (alarm_.imagePath.isEmpty()) {
        imageLabel_->setText("无截图");
        return;
    }

    QString source = alarm_.imagePath;
    bool thumbnailOnly = false;
    if (!QFile::exists(source)) {
        const QString sidecar = thumbnailSidecarPath(source);
        if (!QFile::exists(sidecar)) {
            imageLabel_->setText("截图已清理");
            return;
        }
        source = sidecar;
        thumbnailOnly = true;
    }

    snapshot_ = loadPixmapSafe(source);
    if (snapshot_.isNull()) {
        imageLabel_->setText("截图加载失败");
        return;
    }
    // 文案挂在 imageLabel_ 上是错的（它是"没图"时的占位文本，有图时不显示），
    // 所以缩略图兜底只在窗口标题里说清，避免"这是原图"的误会。
    setWindowTitle(thumbnailOnly ? QString::fromUtf8("报警详情（截图已被容量清理，显示缩略图）")
                                 : QString::fromUtf8("报警详情"));
    zoomPhoto_->setEnabled(true);
    zoomPhoto_->setProperty("thumbnailOnly", thumbnailOnly);
    zoomPhoto_->setText(thumbnailOnly ? "放大缩略图" : "放大查看");
    rescaleScreenshot();
}

// ============================================================================
// 片段那一格（2026-11-06 指定：默认不播，点封面才播）
// ============================================================================
// 【为什么默认不播】四路监控的画面本来就在跑，详情框再常驻一路硬解等于在岗位上
// 多开一条解码线程；点开才起流，关框就停（见析构）。
// 【为什么能播的是 .mp4】库里 video_path 存的是 Annex-B 裸流（.h265/.h264），
// 那是硬编环形缓冲直接落盘的产物，没有容器也没有时长；同名 .mp4 是事后封的一份，
// 只有它能正常播放。判据与 pad_wire 的 clipUrlOf() 同一句。
// 【封面为什么用抓拍图】片段的第一帧要解码才有，为一个封面再起一路流是本末倒置；
// 抓拍与片段是同一时刻，认得出就是那一段。
// ============================================================================
QString AlarmDetailDialog::playableClipPath() const
{
    if (alarm_.videoPath.isEmpty())
        return QString();
    const QFileInfo clip(alarm_.videoPath);
    const QString mp4 = clip.absolutePath() + QLatin1Char('/')
                        + clip.completeBaseName() + QStringLiteral(".mp4");
    return QFile::exists(mp4) ? mp4 : QString();
}

void AlarmDetailDialog::setupVideoPane(QVBoxLayout *mediaCol)
{
    videoPane_ = new QWidget(this);
    videoStack_ = new QStackedLayout(videoPane_);
    videoStack_->setContentsMargins(0, 0, 0, 0);

    videoPoster_ = new QWidget(videoPane_);
    videoPoster_->setStyleSheet(QString("background: %1; border: 1px solid %2; border-radius: 4px;")
                                    .arg(theme::color(theme::BG), theme::color(theme::BORDER)));
    QVBoxLayout *posterLay = new QVBoxLayout(videoPoster_);
    posterLay->setContentsMargins(1, 1, 1, 1);
    posterLay->setSpacing(4);

    clipPosterImage_ = new QLabel(videoPoster_);
    clipPosterImage_->setMinimumSize(320, 180);
    clipPosterImage_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    clipPosterImage_->setAlignment(Qt::AlignCenter);
    posterLay->addWidget(clipPosterImage_, 1);

    clipHint_ = new QLabel(videoPoster_);
    clipHint_->setAlignment(Qt::AlignCenter);
    clipHint_->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_HINT));
    posterLay->addWidget(clipHint_);

    clipView_ = new GLVideoWidget(videoPane_);
    clipView_->setMinimumSize(320, 180);

    videoStack_->addWidget(videoPoster_);   // 0：封面（默认）
    videoStack_->addWidget(clipView_);      // 1：真在放
    videoStack_->setCurrentIndex(0);
    mediaCol->addWidget(videoPane_, 2);

    timeline_ = new ClipTimeline;
    mediaCol->addWidget(timeline_);
    auto *controls = new QHBoxLayout;
    controls->setSpacing(16);
    play_ = new QPushButton("播放");
    replay_ = new QPushButton("重新播放");
    zoomClip_ = new QPushButton("视频全屏");
    for (auto *button : {play_, replay_, zoomClip_}) {
        button->setStyleSheet(theme::mainButton(button == play_ ? theme::BTN_SECONDARY : theme::FIELD));
        controls->addWidget(button);
    }
    mediaCol->addLayout(controls);
    connect(play_, &QPushButton::clicked, this, [this] {
        if (!clipDecoder_ || videoStack_->currentIndex() == 0) {
            startClipPlayback();
            return;
        }
        paused_ = !paused_;
        clipDecoder_->pauseClip(paused_);
        play_->setText(paused_ ? "继续" : "暂停");
    });
    connect(replay_, &QPushButton::clicked, this, &AlarmDetailDialog::startClipPlayback);
    connect(zoomClip_, &QPushButton::clicked, this, [this] { focusMedia(movieColumn_); });
    videoPoster_->installEventFilter(this);
    for (auto *label : {clipPosterImage_, clipHint_})
        label->setAttribute(Qt::WA_TransparentForMouseEvents);
    auto &manager = AlarmManager::instance();
    connect(&manager, &AlarmManager::videoClipAttached, this,
            [this](const QStringList &ids, const QString &path, const QString &web) {
        if (!ids.contains(alarm_.id)) return;
        alarm_.videoPath = path;
        refreshClip();
        if (web.isEmpty()) clipHint_->setText("视频生成失败");
    });
    connect(&manager, &AlarmManager::videoClipSkipped, this,
            [this](const QStringList &ids, const QString &) {
        if (ids.contains(alarm_.id)) clipHint_->setText("视频生成失败");
    });
    // 列表的快照可能早于视频写完，先订阅再补查，消除窗口期。
    if (alarm_.videoPath.isEmpty() && !alarm_.id.isEmpty())
        alarm_.videoPath = AlarmDAO().queryById(alarm_.id).videoPath;
    refreshClip();
}

void AlarmDetailDialog::refreshClip()
{
    const bool ready = !playableClipPath().isEmpty();
    play_->setEnabled(ready);
    replay_->setEnabled(ready);
    zoomClip_->setEnabled(ready || (details_ && details_->isHidden()));
    if (ready) {
        clipHint_->setText("点击播放");
        return;
    }
    if (!alarm_.videoPath.isEmpty()) {
        clipHint_->setText("视频已清理或不可用");
        return;
    }
    const auto &cfg = ConfigManager::instance();
    const auto time = QDateTime::fromString(alarm_.alarmTime, Qt::ISODate);
    const qint64 age = time.msecsTo(QDateTime::currentDateTime());
    const int remaining = (cfg.clipWindow().post + 6) * 1000 - int(qBound<qint64>(0, age, 60000));
    if (!time.isValid() || remaining <= 0 || !cfg.recordingEnabled()) {
        clipHint_->setText("暂无录像");
        return;
    }
    clipHint_->setText("录像生成中");
    QTimer::singleShot(remaining, this, [this] {
        if (clipHint_->text() == "录像生成中") clipHint_->setText("暂无录像");
    });
}

void AlarmDetailDialog::focusMedia(QWidget *pane)
{
    const bool expand = !details_->isHidden();
    details_->setVisible(!expand);
    actions_->setVisible(!expand);
    photoColumn_->setVisible(!expand || pane == photoColumn_);
    movieColumn_->setVisible(!expand || pane == movieColumn_);
    zoomPhoto_->setText(expand ? "返回详情" :
        (zoomPhoto_->property("thumbnailOnly").toBool() ? "放大缩略图" : "放大查看"));
    zoomClip_->setText(expand ? "返回详情" : "视频全屏");
    if (!expand) zoomClip_->setEnabled(play_->isEnabled());
    if (expand && pane == photoColumn_ && clipDecoder_ && !paused_ && videoStack_->currentIndex() == 1)
        play_->click();
    QTimer::singleShot(0, this, [this] { rescaleScreenshot(); });
}

void AlarmDetailDialog::startClipPlayback()
{
    const QString mp4 = playableClipPath();
    stopClipPlayback();
    if (mp4.isEmpty()) {
        refreshClip();
        return;
    }
    // 重新播放使用新解码器，忽略上一轮排队中的进度与结束信号。
    const int id = playbackId_;
    clipDecoder_ = new FFmpegVideoDecoder(nullptr, FFmpegVideoDecoder::InferenceMode::PreviewOnly);
    clipDecoder_->enableClipTimeline();
    connect(clipDecoder_, &FFmpegVideoDecoder::frameReady,
            clipView_, &GLVideoWidget::onFrameReady, Qt::DirectConnection);
    connect(clipDecoder_, &FFmpegVideoDecoder::clipProgress, this,
            [this, id](qint64 pos, qint64 duration, qint64 offset) {
        if (playbackId_ == id) timeline_->setTimes(pos, duration, offset);
    });
    connect(clipDecoder_, &FFmpegVideoDecoder::error, this, [this, id](const QString &msg) {
        if (playbackId_ != id) return;
        qWarning() << "[AlarmDetail] 播放失败" << msg;
        videoStack_->setCurrentIndex(0);
        play_->setText("播放");
        clipHint_->setText("播放失败，请重试");
    });
    connect(clipDecoder_, &FFmpegVideoDecoder::finished, this, [this, id] {
        if (playbackId_ != id || videoStack_->currentIndex() != 1) return;
        timeline_->finish();
        videoStack_->setCurrentIndex(0);
        play_->setText("播放");
        clipHint_->setText("播放结束");
    });
    paused_ = false;
    timeline_->setTimes(0, 0, -1);
    play_->setText("暂停");
    videoStack_->setCurrentIndex(1);
    clipDecoder_->start(mp4);
}

void AlarmDetailDialog::stopClipPlayback()
{
    ++playbackId_;
    if (clipDecoder_) {
        clipDecoder_->stop();
        delete clipDecoder_;
        clipDecoder_ = nullptr;
    }
    if (videoStack_) videoStack_->setCurrentIndex(0);
}

bool AlarmDetailDialog::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::MouseButtonRelease) {
        if (watched == videoPoster_ && play_->isEnabled()) {
            startClipPlayback();
            return true;
        }
        if (watched == imageLabel_ && !snapshot_.isNull()) {
            focusMedia(photoColumn_);
            return true;
        }
    }
    return QDialog::eventFilter(watched, event);
}

void AlarmDetailDialog::rescaleScreenshot()
{
    // 减 2 是那条 1px 边框：不减的话 KeepAspectRatio 算出来的图永远比可视区宽 2px，
    // label 会开始考虑滚动条，预览区右下一条边被吃掉。
    if (!snapshot_.isNull()) {
        if (imageLabel_) {
            const QSize box = imageLabel_->size() - QSize(2, 2);
            imageLabel_->setPixmap(snapshot_.scaled(box, Qt::KeepAspectRatio,
                                                    Qt::SmoothTransformation));
        }
        // 封面用的是同一张抓拍（片段第一帧要解码才有，为一个封面再起一路不值当），
        // 所以缩放判据与上面完全一致，只是目标格子换成视频那一格。
        if (clipPosterImage_) {
            const QSize box = clipPosterImage_->size() - QSize(2, 2);
            clipPosterImage_->setPixmap(snapshot_.scaled(box, Qt::KeepAspectRatio,
                                                         Qt::SmoothTransformation));
        }
    }
}

// 转发给 rescaleScreenshot——本框的尺寸来源有三条（构造时的 resize、全屏/窗口切换、
// 用户拖拽），只有接事件这一条路能让图跟得上。
void AlarmDetailDialog::resizeEvent(QResizeEvent *event)
{
    QDialog::resizeEvent(event);
    rescaleScreenshot();
}

// 「确认误报」：唯一的二次确认。改用 QtHelper::askConfirm() 的大按钮框：
//   - 系统 QMessageBox 的按钮是窗口管理器画的，实测 24~28px，戴手套按不准；
//   - 询问框置顶 + 按本详情框所在屏居中（双屏调试机上 primary 是外接无触摸屏）；
//   - 默认落在"取消"，避免查看报警时误把有效报警标成误报。
void AlarmDetailDialog::onMarkFalsePositive()
{
    if (QtHelper::askConfirm(this, tr("确认误报"),
                             tr("确定将此报警标记为误报？\n标记后状态将变为误报。"), true)
        == QMessageBox::Ok) {
        emit alarmMarkedFalsePositive(alarm_.id);
        accept();
    }
}

void AlarmDetailDialog::onMarkNormal()
{
    emit alarmAcknowledged(alarm_.id);
    accept();
}

// ============================================================================
// 处置区（2026-11-06 加）
// ============================================================================
// 【为什么表单在框里、写库在外面】本框一直的信条是"只读不改"（见头文件），
// 状态变化都 emit 给调用方。处置多了两个字段（选项 + 意见）和一批照片文件，
// 但改库仍然只有 AlarmManager::disposeAlarmById() 一处（它同时动内存窗口那份副本，
// 少动一处就会被关机时的整批回写打回 pending）。
// 【选项表】读 alarm_labels::disposeOptions()，与 Pad 的 GET /api/alarms/{id}/dispose-options
// 同一份，所以两端看到的四条措辞永远一致；库里另存一列 dispose_option_id，
// 以后改措辞不至于让"已现场纠正"的历史统计接不上。
// 【照片只能拍】CaptureDialog 里没有相册入口，这是 2026-11-06 现场明确指定的口径：
// 整改照片要证明人到过现场，从相册挑一张旧图等于伪造证据。
// 【终态不回退】status 已是 disposed/false_alarm 的行只回显，不铺表单：库里那条
// UPDATE 带终态守卫（AlarmDAO::dispose），按钮铺出来按下去必然"没反应"，比不铺更坏。
// ============================================================================
void AlarmDetailDialog::setupDisposeArea(QVBoxLayout *mainLay)
{
    const bool terminal = alarm_.status == QLatin1String("disposed")
                          || alarm_.status == QLatin1String("false_alarm");

    auto sectionLabel = [this](const QString &text) {
        QLabel *lbl = new QLabel(text, this);
        lbl->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_HINT));
        return lbl;
    };

    if (terminal) {
        // 回显：库里已经有的那几项。照片只报张数——缩略图条留给后续版本，
        // 现在把"谁在什么时候按哪条措施处置的"说清楚就够判了。
        mainLay->addWidget(sectionLabel(QString::fromUtf8("处置记录")));
        QFormLayout *grid = new QFormLayout();
        grid->setHorizontalSpacing(10);
        grid->setVerticalSpacing(6);
        grid->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        grid->setRowWrapPolicy(QFormLayout::WrapLongRows);
        auto addRow = [&grid, this](const QString &label, const QString &value) {
            QLabel *lbl = new QLabel(label + QStringLiteral("："), this);
            lbl->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_HINT));
            QLabel *val = new QLabel(value, this);
            val->setStyleSheet(theme::text(theme::TEXT, theme::FS_BODY));
            val->setTextInteractionFlags(Qt::TextSelectableByMouse);
            val->setWordWrap(true);  // 整改意见等长文本换行，避免被水平截断
            val->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
            grid->addRow(lbl, val);
        };
        const int photoCount = disposePhotoCountFromJson(alarm_.disposePhoto);
        addRow(QString::fromUtf8("处置措施"),
               session::ConstructionInfo::display(alarm_.disposeResult));
        addRow(QString::fromUtf8("整改意见"), session::ConstructionInfo::display(alarm_.remark));
        addRow(QString::fromUtf8("处置人"),
               session::ConstructionInfo::display(alarm_.disposeUserName));
        addRow(QString::fromUtf8("处置时间"),
               session::ConstructionInfo::display(alarm_.disposeTime));
        addRow(QString::fromUtf8("处置照片"),
               photoCount > 0 ? QStringLiteral("%1 张").arg(photoCount)
                              : QString::fromUtf8("无"));
        mainLay->addLayout(grid);
        return;
    }

    disposeForm_ = new QWidget(this);
    QVBoxLayout *form = new QVBoxLayout(disposeForm_);
    form->setContentsMargins(0, 0, 0, 0);
    form->setSpacing(6);

    form->addWidget(sectionLabel(QString::fromUtf8("处置（单选，必填）")));


    QGridLayout *options = new QGridLayout();
    options->setHorizontalSpacing(14);
    options->setVerticalSpacing(6);
    disposeGroup_ = new QButtonGroup(disposeForm_);
    disposeGroup_->setExclusive(true);
    int optionIndex = 0;
    for (const alarm_labels::DisposeOption &one : alarm_labels::disposeOptions()) {
        QRadioButton *rb = new QRadioButton(one.label, disposeForm_);
        // P0/P2：点选区从 20px 抬到 36px，戴手套时不必瞄准文字本身。
        rb->setStyleSheet(QString("QRadioButton { color: %1; font-size:%2px; }"
                                  "QRadioButton::indicator { width:36px; height:36px; }")
                              .arg(theme::color(theme::TEXT))
                              .arg(theme::FS_BODY));
        rb->setProperty("optionId", one.id);
        disposeGroup_->addButton(rb, one.id);
        rb->setMinimumHeight(theme::TOUCH_MAIN_H);
        options->addWidget(rb, optionIndex / 4, optionIndex % 4);
        ++optionIndex;
    }
    form->addLayout(options);

    QHBoxLayout *remarkLay = new QHBoxLayout();
    remarkLay->setSpacing(10);
    QLabel *remarkLbl = new QLabel(QString::fromUtf8("整改意见"), disposeForm_);
    remarkLbl->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_HINT));
    remarkLay->addWidget(remarkLbl);
    disposeRemark_ = new QLineEdit(disposeForm_);
    disposeRemark_->setPlaceholderText(QString::fromUtf8("可留空，最多 200 字"));
    disposeRemark_->setMaxLength(200);
    disposeRemark_->setStyleSheet(
        QString("QLineEdit { color: %1; background: %2; border: 1px solid %3;"
                " border-radius: 4px; padding: 6px 10px; font-size:%4px; }")
            .arg(theme::color(theme::TEXT), theme::color(theme::FIELD), theme::color(theme::BORDER))
            .arg(theme::FS_BODY));
    remarkLay->addWidget(disposeRemark_, 1);
    form->addLayout(remarkLay);

    // P2：本机无虚拟键盘，备注以“点选模板”为主；自由输入只是补充，不是必经路径。

    auto *remarkTpl = new QGridLayout();
    remarkTpl->setHorizontalSpacing(10);
    remarkTpl->setVerticalSpacing(8);
    const QStringList templates = {
        QStringLiteral("已制止"), QStringLiteral("已整改"),
        QStringLiteral("教育提醒"), QStringLiteral("现场围挡"),
        QStringLiteral("设备误报"), QStringLiteral("已上报")
    };
    for (int i = 0; i < templates.size(); ++i) {
        auto *b = new QPushButton(templates.at(i), disposeForm_);
        b->setMinimumHeight(theme::TOUCH_MAIN_H);
        b->setStyleSheet(theme::mainButton(theme::FIELD));
        connect(b, &QPushButton::clicked, this, [this, text = templates.at(i)]() {
            if (disposeRemark_)
                disposeRemark_->setText(text);
        });
        remarkTpl->addWidget(b, i / 6, i % 6);
    }
    form->addLayout(remarkTpl);

    QHBoxLayout *photoLay = new QHBoxLayout();
    photoLay->setSpacing(10);
    snapButton_ = new QPushButton(QString::fromUtf8("拍照"), disposeForm_);
    snapButton_->setMinimumSize(160, theme::TOUCH_MAIN_H);
    snapButton_->setStyleSheet(theme::mainButton(theme::FIELD));
    connect(snapButton_, &QPushButton::clicked, this, &AlarmDetailDialog::onTakeDisposePhoto);
    photoLay->addWidget(snapButton_);

    auto *clearButton = new QPushButton(QString::fromUtf8("清空照片"), disposeForm_);
    clearButton->setMinimumSize(160, theme::TOUCH_MAIN_H);
    clearButton->setStyleSheet(theme::mainButton(theme::FIELD));
    // 清掉的是"本框现拍、还没提交"的那些，所以删文件是安全的：库里这条还是 pending。
    connect(clearButton, &QPushButton::clicked, this, [this]() {
        if (disposePhotos_.isEmpty())
            return;
        if (QtHelper::askConfirm(this, QStringLiteral("清空照片"),
                                 QStringLiteral("确定清空本次已拍的 %1 张照片吗？")
                                     .arg(disposePhotos_.size())) != QMessageBox::Ok) {
            return;
        }
        for (const QString &abs : disposePhotos_)
            QFile::remove(abs);
        disposePhotos_.clear();
        photoCountLabel_->setText(QString::fromUtf8("照片 0/%1 张").arg(kMaxDisposePhotos));
    });
    photoLay->addWidget(clearButton);

    photoCountLabel_ = new QLabel(
        QString::fromUtf8("照片 0/%1 张").arg(kMaxDisposePhotos), disposeForm_);
    photoCountLabel_->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_HINT));
    photoLay->addWidget(photoCountLabel_);
    photoLay->addStretch();
    form->addLayout(photoLay);

    mainLay->addWidget(disposeForm_);
}

void AlarmDetailDialog::onTakeDisposePhoto()
{
    if (disposePhotos_.size() >= kMaxDisposePhotos)
        return;
    if (!isSafeAlarmIdForPath(alarm_.id)) {
        QMessageBox::warning(this, QString::fromUtf8("处置"),
                             QString::fromUtf8("这条报警的 id 不适合建照片目录，已拒绝拍照。"));
        return;
    }

    // 目录完全由本机定：<媒体根>/dispose/<alarmId>/，与 POST /api/alarms/{id}/dispose
    // 那一套同名同序（dispose1.jpg…）。alarmId 是 UUID，不含路径分隔符，所以拼进去安全；
    // Pad 那边要校验 [A-Za-z0-9_-] 是因为 id 由对端带上来，这里不是。
    const QString dir = QDir(mediaRootAbs()).filePath(
        QStringLiteral("dispose/%1").arg(alarm_.id));

    CaptureDialog dlg(dir, kMaxDisposePhotos - disposePhotos_.size(), this);
    if (dlg.exec() != QDialog::Accepted)
        return;   // 拍照框自己会把没被采用的那张删掉，这里不用收尾

    for (const QString &abs : dlg.photoPaths()) {
        if (disposePhotos_.contains(abs))
            continue;
        disposePhotos_ << abs;
        disposePhotosTaken_ << abs;
    }
    photoCountLabel_->setText(
        QString::fromUtf8("照片 %1/%2 张")
            .arg(disposePhotos_.size()).arg(kMaxDisposePhotos));
}

void AlarmDetailDialog::onSubmitDispose()
{
    QAbstractButton *chosen = disposeGroup_ ? disposeGroup_->checkedButton() : nullptr;
    if (!chosen) {
        QMessageBox::warning(this, QString::fromUtf8("处置"),
                             QString::fromUtf8("先选一条处置措施。"));
        return;
    }

    // 单张超 5MB 的按 §4.2 拒收。这里**不放行提交**：剔掉就交上去的话，界面上一句
    // "请重拍"和库里一条"已处置"会同时存在，岗位分不清自己到底处置过没有。
    QJsonArray stored;
    QStringList oversized;
    for (const QString &abs : disposePhotos_) {
        const QFileInfo info(abs);
        if (!info.exists())
            continue;                       // 已经被删掉的（拍照框里点过"删除"）不算
        if (info.size() > kMaxDisposePhotoBytes) {
            oversized << info.fileName();
            continue;
        }
        // 库里存**相对媒体根**的路径，出 URL 时才拼前缀（与 pad 那条写入口一致）
        stored.append(QDir(mediaRootAbs()).relativeFilePath(abs));
    }
    if (!oversized.isEmpty()) {
        QMessageBox::warning(
            this, QString::fromUtf8("处置"),
            QString::fromUtf8("有 %1 张超过 5MB（%2），请重拍后再提交。")
                .arg(oversized.size()).arg(oversized.join(QStringLiteral("、"))));
        return;
    }

    const QString measure = chosen->text();
    const QString remark = disposeRemark_ ? disposeRemark_->text().trimmed() : QString();
    const QString photosJson =
        QString::fromUtf8(QJsonDocument(stored).toJson(QJsonDocument::Compact));

    // P2：处置是不可轻易回退的终态，提交前统一二次确认，并把措施/备注摘要念给用户听。
    if (QtHelper::askConfirm(this, QStringLiteral("确认提交处置"),
                             QStringLiteral("措施：%1\n备注：%2\n照片：%3 张\n\n提交后该报警进入终态。")
                                 .arg(measure, remark.isEmpty() ? QStringLiteral("（空）") : remark)
                                 .arg(stored.size())) != QMessageBox::Ok) {
        return;
    }

    // 先落库、写成了才 accept()：顺序反过来就是"框关了、照片留在盘上、库里那条还是
    // pending"——那是比报错更难发现的状态。失败时表单原样留着（照片还在列表里），
    // 用户改一下就能重试。
    QString err;
    if (!ui::commitAlarmDisposal(alarm_.id, measure, remark,
                                 chosen->property("optionId").toInt(), photosJson, &err)) {
        QMessageBox::warning(this, QString::fromUtf8("处置没写进去"), err);
        return;
    }

    // 亮"已提交"再关框：accept() 之后会走 reject/closeEvent 那两条收口路径，
    // 没有这个标记就会把刚交出去的照片从盘上删掉。
    submitted_ = true;
    emit alarmDisposed(alarm_.id);
    accept();
}

void AlarmDetailDialog::discardUnsubmittedPhotos()
{
    if (submitted_)
        return;
    for (const QString &abs : disposePhotosTaken_) {
        if (!disposePhotos_.contains(abs))
            QFile::remove(abs);   // 拍照框里被"删除"掉的那张它也自己删了，这里只兜漏
    }
    for (const QString &abs : disposePhotos_)
        QFile::remove(abs);
    disposePhotos_.clear();
    disposePhotosTaken_.clear();
}

void AlarmDetailDialog::reject()
{
    discardUnsubmittedPhotos();
    QDialog::reject();
}

void AlarmDetailDialog::closeEvent(QCloseEvent *event)
{
    discardUnsubmittedPhotos();
    QDialog::closeEvent(event);
}

// ============================================================================
// ui::commitAlarmDisposal - 「提交处置」的落库收口
// ============================================================================
// 处置人取当前扫码登录会话：现场是"谁登录谁处置"，工号/姓名与报警行上那份施工信息
// 同源。没登录时两列都空 —— 宁可空着也不填一个"操作员"上去，那是假数。
namespace ui {

bool commitAlarmDisposal(const QString &alarmId, const QString &measure, const QString &remark,
                         int optionId, const QString &photoPathsJson, QString *err)
{
    const session::ConstructionInfo person = session::ConstructionSession::instance().snapshot();
    QString reason;
    // disposedAtInternal 传空串 = 由 DAO 用本机此刻（点提交就是"现在做完的"）。
    // 走 disposeAlarmById 而不是 AlarmDAO::dispose()：它同时动内存窗口里那份同 id
    // 副本，少了那一步，关机时 syncToDatabase() 的整批 INSERT OR REPLACE 会把这条
    // 处置连带照片路径一起打回 pending（alarm_manager.h 上那段注释记的就是这个坑）。
    const bool ok = AlarmManager::instance().disposeAlarmById(
        alarmId, measure, remark, person.personId, person.personName,
        photoPathsJson, QString(), optionId, &reason);
    if (!ok && err)
        *err = reason.isEmpty() ? QString::fromUtf8("库里没写成，请重试") : reason;
    return ok;
}

}  // namespace ui
