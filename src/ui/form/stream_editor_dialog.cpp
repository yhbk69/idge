/**
 * @file stream_editor_dialog.cpp
 * @brief 视频流注册表（config 的 video.sources[]）编辑对话框实现
 *
 * 三条硬规矩（改动前先读，违反了就会造出"界面与配置不是一个东西"）：
 *   1. 编辑的是 streams_ 这份**工作副本**，取消 = 磁盘与内存都不动；只有 onAccept()
 *      里那一句 save() 会落盘（setVideoSource/removeVideoSource 都只改 root_）；
 *   2. 流的 **id 只读**：改 id 等于换一条流、所有引用变悬空，所以新建/删除是唯一入口；
 *   3. 本对话框只说"我动过哪几条流"（touchedSourceIds()），**不碰任何通道**——
 *      要不要重开那几路、怎么重开，是调用方 frmMain::openStreamManager() 的决定。
 *
 * 线程：纯 GUI 线程模态对话框（exec 期间主窗被挡住），没有后台线程、没有定时器。
 * 触屏口径：管理界面只有「名称 + 每行一颗编辑按钮」的列表；点「编辑」弹
 * StreamFormDialog（十二行表单，QScrollArea）查看和修改该条流。完整地址/参数
 * 只进列表行的 tooltip（鼠标悬停核对），界面聚焦名称与编辑操作。
 * 两个对话框都是运行期才 new 的，frmMain 构造末尾那次全量扫描扫不到，
 * 滚动件要显式挂 QScroller（见各自 buildUi 与 src/ui/form/README.md）。
 */
#include "stream_editor_dialog.h"

#include "theme.h"
#include "qthelper.h"   // enableTouchScroll：运行期才建的对话框，构造末尾的全量扫描扫不到它

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QSizePolicy>
#include <QSpinBox>
#include <QVBoxLayout>

// ============================================================
// 视频流注册表编辑（video.sources[]）
// ============================================================
// 为什么要有这个对话框：把"通道里手填地址"改成"通道引用流 id"之后，
// 现场需要一个能看见并维护这张表的地方。只靠手改 JSON 的话，
// 四路通道 + 智能识别共用的那只摄像头就会各写各的地址（改一处漏三处）。
//
// 一条流的 id 在这里是**只读**的：改名等于换一条流，所有引用它的通道都会变成
// 悬空引用（解析不出来 → 那一路直接不开）。与其在界面上做"改名 + 顺手改所有引用"
// 这套容易漏的联动，不如让新建/删除成为唯一的入口。
// ============================================================

namespace {

// 类型档：与 ConfigManager 里 type 的取值一一对应（"mp4" 会被归一成 "file"，
// 所以界面上不再单独给一档，避免同一个东西出现两种写法）
const char *const kTypes[] = {"file", "camera", "rtsp", "rtmp"};
// 摄像头输入格式档。空串 = 不指定，交给解码循环里的三档协商（nv12→yuyv→mjpeg）
const char *const kInputFormats[] = {"", "nv12", "yuyv", "mjpeg"};

QString streamListName(const VideoSourceCfg &s)
{
    // 列表只显示"名称"，聚焦于名称与编辑；note 就是给人看的名字，空则回退 id 保证可区分。
    return s.note.isEmpty() ? s.id : s.note;
}

// 完整地址/参数只进 tooltip（鼠标悬停），不占列表版面——界面保持简洁。
QString streamToolTipText(const VideoSourceCfg &s)
{
    return QStringLiteral("流 id：%1\n类型：%2\n地址：%3\n备注：%4\n打开超时：%5 ms ｜ 断流重连：%6 ms")
        .arg(s.id, s.type.isEmpty() ? QStringLiteral("(自动判型)") : s.type,
             s.url.isEmpty() ? QStringLiteral("(空)") : s.url,
             s.note.isEmpty() ? QStringLiteral("(无)") : s.note)
        .arg(s.timeoutMs)
        .arg(s.reconnectMs);
}

// "要不要重开这一路"的判据：影响解码线程的参数任一项变了才算。
// 只改备注不算 touched——备注不影响解码，重开一次要漏一份 NPU 上下文，不能白重开。
bool paramsChanged(const VideoSourceCfg &a, const VideoSourceCfg &b)
{
    return a.url != b.url || a.type != b.type || a.loop != b.loop
        || a.hardwareDecode != b.hardwareDecode || a.width != b.width
        || a.height != b.height || a.fps != b.fps || a.inputFormat != b.inputFormat
        || a.timeoutMs != b.timeoutMs || a.reconnectMs != b.reconnectMs;
}

} // namespace

// ============================================================
// StreamFormDialog：单条流的参数表单弹窗
// ============================================================

/**
 * @brief 用传入的那条流灌好表单并弹窗
 * @param in 要查看/修改的流（值拷贝，取消就什么都不发生）
 *
 * 类型/输入格式用 findData 匹配，**匹配不到就退到第 0 项**（"(自动判型)"/空串）：
 * 手改 JSON 写出注册表里没有的类型时，界面按"不指定"显示，而 data 落回空串——
 * 用户只要不再点确定，原值不会被改；一旦点了确定，这条未识别的类型会被抹成"不指定"。
 */
StreamFormDialog::StreamFormDialog(const VideoSourceCfg &in, QWidget *parent)
    : QDialog(parent), src_(in)
{
    setWindowTitle(QStringLiteral("编辑视频流"));
    // 默认给大屏幅：十三行表单在 10 寸屏上尽量一屏多看几行，减少滚动
    setMinimumSize(680, 620);
    resize(1200, 1600);
    buildUi();
}

/**
 * @brief 十二行表单 + 确定/取消，整体包 QScrollArea 并显式挂 QScroller
 *
 * 十三行（含流 id）× 触屏档最小高（theme::TOUCH_FIELD_H）已经高过对话框的最小高度，
 * 不滚动就只能把控件压回非触屏尺寸——那是本目录明确禁止的取舍。
 * 确定/取消显式写中文：Qt 的默认按钮文案取自 QPlatformTheme，项目带的 .qm
 * 那个上下文一条都没译（实测），不写就是 OK/Cancel。
 */
void StreamFormDialog::buildUi()
{
    auto *root = new QVBoxLayout(this);
    root->setSpacing(10);

    auto *form = new QFormLayout;
    form->setSpacing(8);
    form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);

    idEdit_ = new QLineEdit(src_.id);
    idEdit_->setReadOnly(true);   // 见文件头：改名 = 换一条流，这里不给这个口子
    idEdit_->setMinimumHeight(theme::TOUCH_FIELD_H);
    idEdit_->setStyleSheet(theme::field());
    form->addRow(QStringLiteral("流 id"), idEdit_);

    typeCombo_ = new QComboBox;
    typeCombo_->setMinimumHeight(theme::TOUCH_FIELD_H);
    theme::makeComboTouch(typeCombo_);   // 弹层行高：本体够大但弹层仍是鼠标档就点不中
    for (const char *t : kTypes) {
        typeCombo_->addItem(QString::fromLatin1(t), QString::fromLatin1(t));
    }
    typeCombo_->insertItem(0, QStringLiteral("(自动判型)"), QString());
    const int typeIdx = typeCombo_->findData(src_.type);
    typeCombo_->setCurrentIndex(typeIdx >= 0 ? typeIdx : 0);
    form->addRow(QStringLiteral("类型"), typeCombo_);

    urlEdit_ = new QLineEdit(src_.url);
    urlEdit_->setPlaceholderText(QStringLiteral("/dev/video41 ｜ /path/to/a.mp4 ｜ rtsp://…"));
    urlEdit_->setMinimumHeight(theme::TOUCH_FIELD_H);
    urlEdit_->setStyleSheet(theme::field());
    // 长地址在单行输入框里可左右滚动查看；不加「浏览」「查看全文」类按钮，保持简洁。
    form->addRow(QStringLiteral("地址"), urlEdit_);

    widthSpin_ = new QSpinBox;
    widthSpin_->setRange(0, 8192);
    widthSpin_->setSpecialValueText(QStringLiteral("不指定"));
    widthSpin_->setSuffix(QStringLiteral(" px"));
    widthSpin_->setMinimumHeight(theme::TOUCH_FIELD_H);
    widthSpin_->setValue(src_.width);
    form->addRow(QStringLiteral("宽（仅摄像头）"), widthSpin_);

    heightSpin_ = new QSpinBox;
    heightSpin_->setRange(0, 8192);
    heightSpin_->setSpecialValueText(QStringLiteral("不指定"));
    heightSpin_->setSuffix(QStringLiteral(" px"));
    heightSpin_->setMinimumHeight(theme::TOUCH_FIELD_H);
    heightSpin_->setValue(src_.height);
    form->addRow(QStringLiteral("高（仅摄像头）"), heightSpin_);

    fpsSpin_ = new QSpinBox;
    fpsSpin_->setRange(0, 240);
    fpsSpin_->setSpecialValueText(QStringLiteral("默认 30"));
    fpsSpin_->setSuffix(QStringLiteral(" fps"));
    fpsSpin_->setMinimumHeight(theme::TOUCH_FIELD_H);
    fpsSpin_->setValue(src_.fps);
    form->addRow(QStringLiteral("帧率（仅摄像头）"), fpsSpin_);

    inputFormatCombo_ = new QComboBox;
    inputFormatCombo_->setMinimumHeight(theme::TOUCH_FIELD_H);
    theme::makeComboTouch(inputFormatCombo_);
    // 空串档按**内容**判（审计 P3-2）：kInputFormats 每项都是非空指针指向空串，
    // 旧写法 `f ? ... : ...` 的假分支永不可达，第一项显示成一片空白。data 保持
    // 空串=不指定，只换显示文案。
    for (const char *f : kInputFormats) {
        const QString data = QString::fromLatin1(f);
        inputFormatCombo_->addItem(data.isEmpty() ? QStringLiteral("自动（三档协商）") : data,
                                   data);
    }
    const int fmtIdx = inputFormatCombo_->findData(src_.inputFormat);
    inputFormatCombo_->setCurrentIndex(fmtIdx >= 0 ? fmtIdx : 0);
    form->addRow(QStringLiteral("输入格式"), inputFormatCombo_);

    loopCheck_ = new QCheckBox(QStringLiteral("文件播完回到开头（loop）"));
    loopCheck_->setMinimumHeight(theme::TOUCH_FIELD_H);
    loopCheck_->setChecked(src_.loop);
    form->addRow(QString(), loopCheck_);

    hwCheck_ = new QCheckBox(QStringLiteral("硬件解码（rkmpp；关掉走 CPU 软解）"));
    hwCheck_->setMinimumHeight(theme::TOUCH_FIELD_H);
    hwCheck_->setChecked(src_.hardwareDecode);
    form->addRow(QString(), hwCheck_);

    timeoutSpin_ = new QSpinBox;
    timeoutSpin_->setRange(0, 120000);
    timeoutSpin_->setSingleStep(500);
    timeoutSpin_->setSpecialValueText(QStringLiteral("不限"));
    timeoutSpin_->setSuffix(QStringLiteral(" ms"));
    timeoutSpin_->setMinimumHeight(theme::TOUCH_FIELD_H);
    timeoutSpin_->setValue(src_.timeoutMs);
    form->addRow(QStringLiteral("打开超时"), timeoutSpin_);

    reconnectSpin_ = new QSpinBox;
    reconnectSpin_->setRange(0, 120000);
    reconnectSpin_->setSingleStep(500);
    reconnectSpin_->setSpecialValueText(QStringLiteral("不重连"));
    reconnectSpin_->setSuffix(QStringLiteral(" ms"));
    reconnectSpin_->setMinimumHeight(theme::TOUCH_FIELD_H);
    reconnectSpin_->setValue(src_.reconnectMs);
    form->addRow(QStringLiteral("断流重连间隔"), reconnectSpin_);

    noteEdit_ = new QLineEdit(src_.note);
    noteEdit_->setPlaceholderText(QStringLiteral("东门摄像头"));
    noteEdit_->setMinimumHeight(theme::TOUCH_FIELD_H);
    noteEdit_->setStyleSheet(theme::field());
    form->addRow(QStringLiteral("备注"), noteEdit_);

    auto *formScroll = new QScrollArea;
    formScroll->setWidgetResizable(true);
    formScroll->setFrameShape(QFrame::NoFrame);
    // 横向永远不滚（表单随宽度自适应）；纵向保留滚动条——它只在内容超高时出现，
    // 兼作"下面还有行"的视觉线索，触屏拖滚已由 enableTouchScroll 兜住。
    formScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *formHost = new QWidget;
    formHost->setLayout(form);
    formScroll->setWidget(formHost);
    QtHelper::enableTouchScroll(formScroll);   // 运行期才建的对话框，全量扫描扫不到它
    root->addWidget(formScroll, 1);

    auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    btns->button(QDialogButtonBox::Ok)->setText(QStringLiteral("确定"));
    btns->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
    connect(btns, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(btns, &QDialogButtonBox::rejected, this, &QDialog::reject);
    root->addWidget(btns);
}

/// 表单当前值组装回完整流定义；id 恒取传入值（只读，不给换流的口子）
VideoSourceCfg StreamFormDialog::result() const
{
    VideoSourceCfg s = src_;
    s.type = typeCombo_->currentData().toString();
    s.url = urlEdit_->text().trimmed();
    s.width = widthSpin_->value();
    s.height = heightSpin_->value();
    s.fps = fpsSpin_->value();
    s.inputFormat = inputFormatCombo_->currentData().toString();
    s.loop = loopCheck_->isChecked();
    s.hardwareDecode = hwCheck_->isChecked();
    s.timeoutMs = timeoutSpin_->value();
    s.reconnectMs = reconnectSpin_->value();
    s.note = noteEdit_->text().trimmed();
    return s;
}

// ============================================================
// StreamEditorDialog：名称列表 + 编辑弹窗入口
// ============================================================

/**
 * @brief 建对话框并**立即抓一份注册表快照**作为工作副本
 * @param parent 建议传 frmMain；传 nullptr 也能跑，但会成为独立顶层窗、挡住主窗
 *
 * 每次打开都是新快照：外部手改过 config.json 也能在这里看到最新值（不会显示旧列表），
 * 代价是"开着这个框的同时别的途径改了注册表"会被本次确定覆盖——本目录里只有这里
 * 写 video.sources，实际不会撞。
 */
StreamEditorDialog::StreamEditorDialog(QWidget *parent)
    : QDialog(parent)
{
    setWindowTitle(QStringLiteral("视频流管理"));
    // 触屏优先：列表行要够大；默认给大屏幅，一屏尽量多列几条流
    setMinimumSize(680, 560);
    resize(760, 680);

    ConfigManager &cfg = ConfigManager::instance();
    streams_ = cfg.videoSources();

    buildUi();
    refreshList();
}

void StreamEditorDialog::buildUi()
{
    auto *root = new QVBoxLayout(this);
    root->setSpacing(10);

    auto *hint = new QLabel(QStringLiteral(
        "同一只摄像头/同一路地址只写一次，通道与国标推流都按 id 引用它。"));
    hint->setWordWrap(true);
    hint->setStyleSheet(theme::text(theme::TEXT, theme::FS_BODY));
    root->addWidget(hint);

    list_ = new QListWidget;
    list_->setMinimumWidth(420);
    list_->setStyleSheet(theme::field());
    QtHelper::enableTouchScroll(list_);   // 流一多就得拖着滚，触屏没有滚轮
    connect(list_, &QListWidget::currentItemChanged, this,
            [this](QListWidgetItem *, QListWidgetItem *) { updateRowHighlight(); });
    root->addWidget(list_, 1);

    auto *listBtns = new QHBoxLayout;
    auto *addBtn = new QPushButton(QStringLiteral("新建流"));
    addBtn->setMinimumHeight(theme::TOUCH_FIELD_H);
    addBtn->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
    connect(addBtn, &QPushButton::clicked, this, &StreamEditorDialog::addStream);
    listBtns->addWidget(addBtn);

    auto *delBtn = new QPushButton(QStringLiteral("删除"));
    delBtn->setMinimumHeight(theme::TOUCH_FIELD_H);
    delBtn->setStyleSheet(theme::mainButton(theme::DANGER));
    connect(delBtn, &QPushButton::clicked, this, &StreamEditorDialog::removeStream);
    listBtns->addWidget(delBtn);
    root->addLayout(listBtns);

    auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    // 显式写文案而不是等全局过滤器：Qt 的默认按钮文案取自 QPlatformTheme，而项目带的
    // .qm 那个上下文一条都没译（实测），不写就是 OK/Cancel。
    // 排位不用管——Qt 按角色排，实测固定「确定在左、取消在右」，正是本项目的口径。
    btns->button(QDialogButtonBox::Ok)->setText(QStringLiteral("确定"));
    btns->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
    connect(btns, &QDialogButtonBox::accepted, this, &StreamEditorDialog::onAccept);
    connect(btns, &QDialogButtonBox::rejected, this, &QDialog::reject);
    root->addWidget(btns);
}

QString StreamEditorDialog::currentId() const
{
    QListWidgetItem *it = list_ ? list_->currentItem() : nullptr;
    return it ? it->data(Qt::UserRole).toString() : QString();
}

/**
 * @brief 按工作副本 streams_ 重灌名称列表，并把选中复位到 selectId
 * @param selectId 要选中的流 id；空串或**找不到**时退到第一行；列表为空则无选中
 *
 * 全程屏蔽信号：重建列表 + 复位选中**不是**用户动作。列表文字走 Qt::UserRole 存 id，
 * 不靠文字前缀判断（文字是给人看的，会随显示口径改）。
 */
void StreamEditorDialog::refreshList(const QString &selectId)
{
    list_->blockSignals(true);
    list_->clear();
    nameLabels_.clear();
    for (const VideoSourceCfg &s : streams_) {
        auto *it = new QListWidgetItem;
        it->setData(Qt::UserRole, s.id);
        it->setToolTip(streamToolTipText(s));   // 完整地址/参数只进 tooltip，不占列表版面
        it->setSizeHint(QSize(0, theme::TOUCH_FIELD_H + 8));
        list_->addItem(it);

        // 每行：名称 + 编辑。名称取 note（空回退 id），编辑按钮是唯一入口，聚焦名称与编辑。
        auto *rowWidget = new QWidget;
        auto *hl = new QHBoxLayout(rowWidget);
        hl->setContentsMargins(8, 4, 8, 4);
        hl->setSpacing(8);
        auto *name = new QLabel(streamListName(s));
        // Ignored 横向策略：长名称可被压到任意短，编辑按钮不会被顶出条目可视区
        // （不设置的话 QLabel 的 minimumSizeHint = 全文宽，名称一长按钮就整颗消失）。
        name->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        name->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_BODY));
        hl->addWidget(name, 1);
        auto *editBtn = new QPushButton(QStringLiteral("编辑"));
        editBtn->setMinimumHeight(theme::TOUCH_FIELD_H);
        editBtn->setStyleSheet(theme::mainButton(theme::BTN_SECONDARY));
        const int rowIdx = list_->count() - 1;
        connect(editBtn, &QPushButton::clicked, this, [this, rowIdx]() { editStreamRow(rowIdx); });
        hl->addWidget(editBtn);
        list_->setItemWidget(it, rowWidget);
        nameLabels_.insert(s.id, name);
    }
    int row = -1;
    for (int i = 0; i < list_->count(); ++i) {
        if (list_->item(i)->data(Qt::UserRole).toString() == selectId) {
            row = i;
            break;
        }
    }
    if (row < 0 && list_->count() > 0)
        row = 0;   // 要选的那条不在了（新建取消/被删）：退到第一行
    list_->setCurrentRow(row);
    list_->blockSignals(false);
    updateRowHighlight();
}

/**
 * @brief 点某行的「编辑」：弹出 StreamFormDialog 查看/修改该条流
 *
 * 弹窗拿到的是那条流的**值拷贝**：取消什么都不发生；确定才写回工作副本，
 * 并按 paramsChanged()（影响解码线程的参数）记 touched——只改备注不算。
 * 写回后同步该行名称与 tooltip，两种口径不能各说各话。
 */
void StreamEditorDialog::editStreamRow(int row)
{
    if (row < 0 || row >= list_->count()) {
        return;
    }
    const QString id = list_->item(row)->data(Qt::UserRole).toString();
    for (int i = 0; i < streams_.size(); ++i) {
        if (streams_[i].id != id) {
            continue;
        }
        StreamFormDialog dlg(streams_[i], this);
        if (dlg.exec() != QDialog::Accepted) {
            return;
        }
        const VideoSourceCfg before = streams_[i];
        const VideoSourceCfg next = dlg.result();
        streams_[i] = next;
        if (paramsChanged(before, next) && !touched_.contains(id)) {
            touched_.append(id);
        }
        list_->item(row)->setToolTip(streamToolTipText(next));
        if (QLabel *lbl = nameLabels_.value(id)) {
            lbl->setText(streamListName(next));
        }
        updateRowHighlight();
        return;
    }
}

/**
 * @brief 新建一条流：程序起 id、表单弹窗预填一组能直接跑通的默认值
 *
 * id 形如 stream-01…stream-99（**不重名**，判重只按工作副本里的 id；
 * 通道侧已不再建流，这里是唯一的新建入口）。
 * 试到 99 全占用就沿用最后一个号（不报错、不加后缀）：那样工作副本里会出现两条
 * 同号条目，落盘时后写的赢。注册表里有满 99 条流才会遇到，当前不打算为它加护栏。
 * 弹窗预填的默认地址 assets/test/192.mp4 是**故意给一个一定打得开的**，用户改就行；
 * 取消弹窗 = 不新建（不留半条流）。地址与类型需自行保持一致（无浏览按钮帮忙拨类型）。
 */
void StreamEditorDialog::addStream()
{
    QString id;
    for (int n = 1; n <= 99; ++n) {
        id = QStringLiteral("stream-%1").arg(n, 2, 10, QLatin1Char('0'));
        bool free = true;
        for (const VideoSourceCfg &s : streams_) {
            if (s.id == id) {
                free = false;
                break;
            }
        }
        if (free) {
            break;
        }
    }

    VideoSourceCfg s;
    s.id = id;
    s.type = QStringLiteral("file");
    s.url = QStringLiteral("assets/test/192.mp4");   // 先给一个一定打得开的地址，改它就行
    s.hardwareDecode = true;
    s.loop = true;

    StreamFormDialog dlg(s, this);
    if (dlg.exec() != QDialog::Accepted) {
        return;
    }
    const VideoSourceCfg next = dlg.result();
    streams_.append(next);
    if (!touched_.contains(next.id)) {
        touched_.append(next.id);
    }
    refreshList(next.id);
}

/**
 * @brief 删除选中的流（只改工作副本，真删在 onAccept）
 *
 * 删除前的引用计数问的是 **ConfigManager 里的当前值**而不是工作副本：
 * 本对话框改的是 streams_，通道侧的 source_id 还留在配置里，"谁在用这条流"只能问配置。
 * 计数含两处消费者（video.channels[].source_id 与 gb28181.streams[].source_id），
 * 提示文案必须把两处都说到，否则用户以为只是断了视频通道。
 * 默认按钮是"取消"：这是不可逆的一删（引用被连带清空、那些路会停流），要点确认。
 * 国标那段程序从不写回配置，所以这里只提醒不动它：引用断掉的国标流
 * 下次启动会被整条丢弃（日志给出行号与原因），本次运行仍然照推。
 * 无选中（id 空）时静默返回。
 */
void StreamEditorDialog::removeStream()
{
    const QString id = currentId();
    if (id.isEmpty()) {
        return;
    }
    const int users = ConfigManager::instance().videoSourceReferrerCount(id);
    if (users > 0) {
        // 不可逆的一删：默认按钮落"取消"，回车不会把流删掉。
        if (QtHelper::askConfirm(
                this, QStringLiteral("删除视频流"),
                QStringLiteral("这条流正被 %1 处引用（视频通道 + 国标推流）。\n"
                               "通道侧的引用会一起清掉（内联地址还在的会继续用内联）；\n"
                               "国标那段程序不写回，引用断掉的流下次启动会被整条丢弃。\n确认删除？")
                    .arg(users),
                true)
            != QMessageBox::Ok) {
            return;
        }
    }
    for (int i = 0; i < streams_.size(); ++i) {
        if (streams_[i].id == id) {
            streams_.removeAt(i);
            break;
        }
    }
    if (!touched_.contains(id)) {
        touched_.append(id);
    }
    refreshList();   // 删掉的这条已经不在工作副本里，选中退到第一行
}

/**
 * @brief 按当前选中行刷新列表名称的字重/前景
 *
 * QListWidget 挂了 theme::field() 样式表后，item 背景由 QSS 管、字重/前景仍生效，
 * 所以"选中哪一条"用「加粗 + 正文色」区分（未选 = 不加粗 + 弱色），
 * 与通道模型选择框同一口径（见 src/ui/form/README.md「item-view 的勾选态」）。
 */
void StreamEditorDialog::updateRowHighlight()
{
    const QString cur = currentId();
    for (auto it = nameLabels_.begin(); it != nameLabels_.end(); ++it) {
        const bool sel = (it.key() == cur);
        QFont f = it.value()->font();
        f.setBold(sel);
        it.value()->setFont(f);
        it.value()->setStyleSheet(theme::text(sel ? theme::TEXT : theme::TEXT_MUTED, theme::FS_BODY));
    }
}

/**
 * @brief 确定：校验 → 把工作副本整体写回 ConfigManager → 落盘 → accept
 *
 * 顺序三步不能换，也不可以省掉任何一步：
 *   1. 空地址**当场拦下**（列出所有 blanks）而不是"跳过不写"：跳过之后配置里
 *      留的还是旧地址、界面上是空的，两边不是同一个东西；被拦下时窗口不关，
 *      用户点「编辑」填上或选中它点「删除」即可；
 *   2. 写回时是**整表逐条 setVideoSource**（含没改过的），所以未改条目的字段
 *      也会被这份快照原样覆盖——副作用是"对话框开着时外部改过的那条会被抹掉"，
 *      本目录里只有这里写 sources，实际撞不上；
 *   3. removeVideoSource 放在最后，它内部会连带清掉引用这些流的通道 source_id
 *      （不造悬空引用），调用方再按"引用变了"这条判据去重开那几路。
 * 落盘只有 cfg.save() 这一句：所有 setter 都只改内存 root_（与 ConfigManager
 * 里其余 setter 同一口径），少写这一句就是"点完确定、关程序又回去了"。
 * 表单值在弹窗确定时就已进工作副本（见 editStreamRow），这里没有"固化当前表单"那一步。
 */
void StreamEditorDialog::onAccept()
{
    QStringList blanks;
    for (const VideoSourceCfg &s : streams_) {
        if (s.url.trimmed().isEmpty()) {
            blanks << s.id;
        }
    }
    if (!blanks.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("视频流地址为空"),
                             QStringLiteral("以下流还没有地址：%1\n请点它的「编辑」填上地址，或选中它点「删除」。")
                                 .arg(blanks.join(QStringLiteral("、"))));
        return;
    }

    ConfigManager &cfg = ConfigManager::instance();
    for (const VideoSourceCfg &s : streams_) {
        cfg.setVideoSource(s);
    }
    for (const QString &id : touched_) {
        bool stillExists = false;
        for (const VideoSourceCfg &s : streams_) {
            if (s.id == id) {
                stillExists = true;
                break;
            }
        }
        if (!stillExists) {
            cfg.removeVideoSource(id);   // 同时清掉引用它的通道的 source_id（不造悬空）
        }
    }
    // 上面全是改内存里的 root_，落盘只有这一句：setVideoSource/removeVideoSource
    // 都不自己写盘（与 ConfigManager 里所有 setter 同一口径），少了它关程序即丢。
    cfg.save();
    QDialog::accept();
}
