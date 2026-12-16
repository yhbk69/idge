// ============================================================================
// video_alarm_widget.cpp - 视频监控页右侧"最近报警"卡片面板实现
// ============================================================================
//
// 【所属模块】src/ui/widgets。数据源是 AlarmManager 的**内存窗口**（最近 1000 条
//   里取最新 20 条，滤掉误报），不是数据库 —— 全量历史检索在 alarm_list_widget。
// 【一条不变式】items_ 的 key 集合 ≡ shownIds_，且 shownIds_ 的顺序就是布局里
//   从上到下的顺序（新→旧）。refreshAlarms() 的全部工作就是让这个不变式重新成立。
//   注意判重比的是**id 序列**：卡片内容变了而 id 集合没变（比如类别名被回填）不会
//   重绘——目前成立是因为卡片显示的类别/置信度/时间/通道在报警产生后就不再改，
//   状态变化（确认/误报）里只有"误报"会动这个集合（被过滤掉→id 少一个）。
// 【耗时口径】稳态一次刷新 = 一次 alarms() 快照拷贝（1~3ms）；
//   全拆重建实测 600~765ms（会挤掉四路 paintGL 8~10 帧），增量化之后剩下的
//   大头是抓拍图解码 —— 所以缩略图必须走 loadThumbnailScaled，不能用 QPixmap(path)。
// 【线程】全部 GUI 线程；列表刷新时机由外部（frmMain 的 400ms 防抖）驱动。
//   本类自带一个单次 QTimer，只用来补读"建卡时抓拍还没落盘"的缩略图（见
//   retryPendingThumbs），不参与数据刷新。
// ============================================================================
#include "video_alarm_widget.h"
#include "alarm_detail_dialog.h"
#include "alarm_labels.h"   // 类名中文显示（label_zh.txt），仅本机 UI
#include "theme.h"
#include "qt_image_utils.h"
#include "perf_probe.h"
#include <QScrollArea>
#include <QElapsedTimer>
#include <QShowEvent>
#include <QDebug>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QVariant>
#include <QPixmap>
#include <QDateTime>
#include <QFile>
#include <QCursor>
#include <QMessageBox>
#include <QScreen>
#include <QGuiApplication>

namespace {

// "这条报警还有图可看吗"：整幅存在，或容量清理后留下的 sidecar 缩略图存在。
// 判据与 AlarmDetailDialog::loadScreenshot 一致——列表判整幅、详情回退 sidecar
// 会让同一条报警在两个地方一个"无图"一个"有图"。
bool alarmImageExists(const QString &path)
{
    return QFile::exists(path) || QFile::exists(thumbnailSidecarPath(path));
}

} // namespace

// 构造只做骨架（setupUi），**不查库**：本面板建好时可能一直不被切到，
// 第一次数据由 showEvent 带进来（外部防抖调 refreshAlarms 时也会被 isVisible() 挡）。
VideoAlarmWidget::VideoAlarmWidget(QWidget *parent)
    : QWidget(parent)
{
    setupUi();
    // 缩略图补读：单次触发，补读完再看还有没有在等的卡片决定是否续上（见 retryPendingThumbs）
    thumbRetryTimer_.setSingleShot(true);
    connect(&thumbRetryTimer_, &QTimer::timeout, this, &VideoAlarmWidget::retryPendingThumbs);
}

// 骨架：标题 + QScrollArea + 一个装卡片的 contentWidget。
// 布局末尾那条 addStretch() 是**必须的**：卡片少于 20 张时它把条目顶在上面，
// 否则多出来的竖向空间会被均分成条目之间的空档（卡片有最小高度，
// 自己不会长大，但会在各自分到的格子里居中）。
// refreshAlarms 的 insertWidget(i, …) 下标也默认这条 stretch 恒在末尾，删掉它就会错位。
void VideoAlarmWidget::setupUi()
{
    // 本面板与「报警数据」页的工具栏 / 操作列处在同一屏列（都贴右缘 280px）。
    // 面板自身必须刷不透明底：切回视频页时只要这块区域没被整页重绘，上一页的
    // 按钮像素就会从面板的透明区里透出来（2026-11-17 现场截图）。类型选择器
    // 只命中自己，不会沿对象树压住子件。
    setAttribute(Qt::WA_StyledBackground, true);
    setStyleSheet(QStringLiteral("VideoAlarmWidget { background: %1; }").arg(theme::color(theme::BG)));

    QVBoxLayout *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 0);
    mainLayout->setSpacing(0);

    // 标题：明确是"待办"而不是历史流水，处置完会自动从这里消失。
    title_ = new QLabel(QStringLiteral("未处理报警"));
    title_->setStyleSheet(QString("color: %1; font-size:%2px; font-weight: bold; padding: 8px 12px; background: %3;")
                             .arg(theme::color(theme::TEXT)).arg(theme::FS_BODY).arg(theme::color(theme::PANEL)));
    mainLayout->addWidget(title_);

    // 滚动区域
    scrollArea_ = new QScrollArea();
    scrollArea_->setWidgetResizable(true);
    scrollArea_->setFrameShape(QFrame::NoFrame);
    scrollArea_->setStyleSheet(QString("QScrollArea { background: %1; border: none; }").arg(theme::color(theme::BG)));

    contentWidget_ = new QWidget();
    contentWidget_->setObjectName("alarmContent");
    // 条目样式（卡片底/悬停/缩略图/两行文字）统一放在 blacksoft.css 的应用级
    // 规则里，按 objectName 命中 —— 不能像以前那样挂在下面这个 setStyleSheet 上：
    // Qt 只给"自己设了样式表的控件"画 QSS 底，纯 QWidget 子件从祖先样式表拿到的
    // background 不会上色（离线实测卡片面一直透明，缩略图和文字直接浮在页面底色上）。
    // 而且外层不能再写无选择器的 background：它会沿对象树把标签也刷成页面底色，
    // 标签因此变成一块块不透明矩形（残影就卡在这些矩形之外）。所以这里只给容器
    // 自己刷底，且用类型选择器。
    contentWidget_->setStyleSheet(
        QStringLiteral("QWidget#alarmContent { background: %1; }").arg(theme::color(theme::BG)));
    contentLayout_ = new QVBoxLayout(contentWidget_);
    contentLayout_->setContentsMargins(8, 8, 8, 8);
    contentLayout_->setSpacing(8);
    contentLayout_->addStretch();

    scrollArea_->setWidget(contentWidget_);
    mainLayout->addWidget(scrollArea_, 1);

    // 空态：无报警时盖住滚动区，给工人一个明确结论，而不是空白。
    emptyLabel_ = new QLabel(QStringLiteral("暂无未处理报警"), this);
    emptyLabel_->setObjectName("alarmEmpty");
    emptyLabel_->setAlignment(Qt::AlignCenter);
    emptyLabel_->setWordWrap(true);
    emptyLabel_->setStyleSheet(QString("color: %1; font-size:%2px; padding: 24px;")
                                   .arg(theme::color(theme::TEXT_MUTED))
                                   .arg(theme::FS_BODY));
    emptyLabel_->hide();
    mainLayout->addWidget(emptyLabel_, 1);
}

// 增量对齐（详见文件头【一条不变式】）。三步的顺序不能换：
//   算 wanted（倒着扫内存窗口，滤误报，攒够 20 就停）→ 与 shownIds_ 比，一样就 return
//   → 删消失的、建新增的。倒着扫是因为 alarms() 是时间升序追加的，
//   最新在末尾，所以这里从 size()-1 往前取，取出来天然就是"新→旧"。
// 只在新报警真的到来时才付建 widget 的代价；已存在的条目一律原地不动。
void VideoAlarmWidget::refreshAlarms()
{
    // 面板不可见（切到别的页面、窗口被隐藏）时重建毫无意义，而这件事发生在 GUI
    // 单线程上：一次全量重建实测 600~765ms，会把 4 路视频的 paintGL 挤掉 8~10 帧。
    // 隐藏期间到达的报警由 showEvent() 补刷。
    if (!isVisible()) return;

    QElapsedTimer probe;
    probe.start();

    // 权威集合：只取待处理（pending），最近 20 条，新→旧。
    // 已确认/已处置/误报都不进这块面板——它是工人的待办，不是历史流水；
    // 历史查询在「报警数据」页。
    const QVector<AlarmRecord> alarms = AlarmManager::instance().alarms();
    const qint64 fetchMs = probe.elapsed();
    QVector<AlarmRecord> wantedRecords;
    wantedRecords.reserve(kMaxDisplay);
    QStringList wantedIds;
    wantedIds.reserve(kMaxDisplay);
    for (int i = alarms.size() - 1; i >= 0 && wantedRecords.size() < kMaxDisplay; --i) {
        if (alarms[i].status != "pending") continue;
        wantedRecords.append(alarms[i]);
        wantedIds.append(alarms[i].id);
    }

    title_->setText(QStringLiteral("未处理报警  %1").arg(AlarmManager::instance().unacknowledgedCount()));
    emptyLabel_->setVisible(wantedIds.isEmpty());
    scrollArea_->setVisible(!wantedIds.isEmpty());

    // 集合与顺序都没变 → 直接返回。没有新报警的刷新只剩上面那次 alarms() 拷贝
    // （1000 条内存记录，实测 1~3ms），这条路径是稳态下的绝大多数。
    if (wantedIds == shownIds_) return;

    // 移除已不在集合内的项：被标误报、或被更新的报警挤出 top-20
    int removedCount = 0;
    for (const QString &id : shownIds_) {
        if (wantedIds.contains(id)) continue;
        QWidget *w = items_.take(id);
        if (w) {
            contentLayout_->removeWidget(w);
            delete w;
            ++removedCount;
        }
        // 卡片没了，补读状态一起清（否则会对着已删除的 widget 空转）
        itemImagePath_.remove(id);
        thumbRetryLeft_.remove(id);
    }

    // 只给新报警建 widget 并按 wanted 下标升序插入，已有项原地不动。
    // 依据：alarms() 按时间顺序追加，过滤只会删项不会改序，所以已有项在 wanted 里的
    // 相对顺序和它们在布局里的相对顺序恒等；升序把新项插到各自目标下标后，
    // 最终序列与 wanted 完全一致。这样每次刷新只剩"新报警那几次"布局插入
    // （原先固定 20 次，每次都是一回 QScrollArea(setWidgetResizable) 布局失效）。
    // 注意 contentLayout_ 末尾那条 addStretch 占位项要一直留在最后：插入下标最大只有
    // wanted.size()-1，而 stretch 位于所有条目之后，因此永不被越过。
    qint64 createMs = 0;
    int createdCount = 0;
    for (int i = 0; i < wantedRecords.size(); ++i) {
        const AlarmRecord &a = wantedRecords[i];
        if (items_.contains(a.id)) continue;
        QElapsedTimer createProbe;
        createProbe.start();
        contentLayout_->insertWidget(i, createAlarmItem(a));  // 内部登记进 items_
        createMs += createProbe.elapsed();
        ++createdCount;
    }
    shownIds_ = wantedIds;

    if (perfProbe() && probe.elapsed() > 5) {
        qWarning() << "[PROBE] refreshAlarms" << probe.elapsed() << "ms items" << wantedIds.size()
                   << "fetch" << fetchMs << "removed" << removedCount
                   << "created" << createdCount << createMs << "ms";
    }
}

// 这是隐藏期间漏掉的那次刷新唯一的补口：不可见时 refreshAlarms 直接 return，
// 外部再怎么防抖都不会把数据带进来，全靠这里补一次。
void VideoAlarmWidget::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    // 隐藏期间的报警不刷新，回到本页时补一次
    refreshAlarms();
    // 隐藏期间补读定时器会直接返回（见 retryPendingThumbs），回页时重新接上
    if (!thumbRetryLeft_.isEmpty())
        scheduleThumbRetry();
}

// ============================================================================
// 缩略图补读（为什么需要：见头文件 kThumbRetryAttempts 的注释）
// ============================================================================
// 只在面板可见时跑：不可见时解码纯属浪费 GUI 线程，回页由 showEvent 重新排。
// 每次只处理仍在 items_ 里的卡片（被挤出 top-20 的已随 refreshAlarms 清掉）。
// 读到图就替换"无图"并出队；仍读不到就消耗一次额度，额度用完放弃（文件被裁剪/丢弃）。
// ============================================================================
void VideoAlarmWidget::retryPendingThumbs()
{
    if (!isVisible())
        return;

    bool keepGoing = false;
    for (auto it = thumbRetryLeft_.begin(); it != thumbRetryLeft_.end(); ) {
        const QString id = it.key();
        const QString path = itemImagePath_.value(id);
        QWidget *card = items_.value(id, nullptr);
        QLabel *thumbLabel = card ? card->findChild<QLabel *>(QStringLiteral("alarmThumb"))
                                  : nullptr;
        if (path.isEmpty() || !thumbLabel) {
            it = thumbRetryLeft_.erase(it);
            continue;
        }

        QPixmap thumb;
        if (alarmImageExists(path))
            thumb = loadThumbnailScaled(path, 88, 66);
        if (!thumb.isNull()) {
            thumbLabel->setText(QString());
            thumbLabel->setPixmap(thumb);
            itemImagePath_.remove(id);
            it = thumbRetryLeft_.erase(it);
            continue;
        }

        if (--it.value() <= 0) {
            thumbLabel->setText("无图");
            itemImagePath_.remove(id);
            it = thumbRetryLeft_.erase(it);
        } else {
            keepGoing = true;
            ++it;
        }
    }

    if (keepGoing)
        scheduleThumbRetry();
}

void VideoAlarmWidget::scheduleThumbRetry()
{
    if (!thumbRetryTimer_.isActive())
        thumbRetryTimer_.start(kThumbRetryIntervalMs);
}

// 建一张卡片：缩略图 + 两行文字，登记进 items_ 后交给调用方落位。
// 调用约束：只在 refreshAlarms 里被调（那里负责 insert 进布局并保证同一 id 只建一次），
// 别处直接调会得到一张"已登记但不在布局里"的隐形卡片 —— items_ 判重会把它当已存在，
// 于是这条报警在界面上永远不出现。
// 内存：parent 为空，靠布局持有；refreshAlarms 删除时是 removeWidget + delete 成对做。
QWidget *VideoAlarmWidget::createAlarmItem(const AlarmRecord &alarm)
{
    // 样式一律靠 objectName 命中 blacksoft.css 里那组应用级规则（QWidget#alarmItem
    // 及其后代），子控件上不要再 setStyleSheet —— 应用级才画得出卡片底（见 setupUi 注释）
    QWidget *itemWidget = new QWidget();
    itemWidget->setObjectName("alarmItem");
    // P0 触屏批次：80→110，侧栏报警卡整卡就是入口，戴手套时 80px 偏窄。
    // 侧栏列宽仍被 .ui 锁 280px；竖向让给命中区，宁可一屏少看几条。
    itemWidget->setMinimumHeight(110);
    // 整张卡片就是入口：光标 + 悬停变色。:hover 对普通 QWidget 要 WA_Hover 才发事件。
    itemWidget->setCursor(Qt::PointingHandCursor);
    itemWidget->setAttribute(Qt::WA_Hover, true);
    itemWidget->setProperty("alarmId", alarm.id);
    itemWidget->installEventFilter(this);

    QHBoxLayout *itemLayout = new QHBoxLayout(itemWidget);
    itemLayout->setContentsMargins(8, 6, 8, 6);
    itemLayout->setSpacing(8);

    // 截图缩略图：走 OpenCV 的 DCT 域 1/8 降采样 + 按路径缓存，
    // 不要在这里用 QPixmap(path) 整幅解码 1280x720（见 loadThumbnailScaled 注释）
    QLabel *imageLabel = new QLabel();
    imageLabel->setObjectName("alarmThumb");
    imageLabel->setFixedSize(88, 66);
    imageLabel->setAlignment(Qt::AlignCenter);

    // 判"有图"必须**整幅或 sidecar 任一存在**：容量裁剪只删整幅、保住 64x48 的
    // *_thumb.jpg（alarm_media_prune 的闸门 1），只判整幅会让"图还在"的老报警显示无图。
    // 与详情框 AlarmDetailDialog::loadScreenshot 同一条判据。
    const bool hasSource = !alarm.imagePath.isEmpty() && alarmImageExists(alarm.imagePath);
    bool thumbShown = false;
    if (hasSource) {
        QElapsedTimer thumbProbe;
        thumbProbe.start();
        QPixmap thumb = loadThumbnailScaled(alarm.imagePath, 88, 66);
        const qint64 thumbMs = thumbProbe.elapsed();
        if (perfProbe() && thumbMs > 3) {
            qWarning() << "[PROBE] thumbnail" << thumbMs << "ms" << alarm.imagePath;
        }
        if (!thumb.isNull()) {
            imageLabel->setPixmap(thumb);
            thumbShown = true;
        } else {
            imageLabel->setText("无图");
        }
    } else {
        imageLabel->setText("无图");
    }

    // 抓拍由解码线程异步落盘：上面这次读失败不代表永远没有（文件可能正在写，
    // 或被 SnapWriter 的队列延后）。只要给了路径就登记有限次补读，读到就替换掉"无图"。
    if (!alarm.imagePath.isEmpty() && !thumbShown) {
        itemImagePath_.insert(alarm.id, alarm.imagePath);
        imageLabel->setText("加载中");
        thumbRetryLeft_.insert(alarm.id, kThumbRetryAttempts);
        scheduleThumbRetry();
    }
    itemLayout->addWidget(imageLabel);

    // 信息区域：两行，先"是什么"再"什么时候/哪一路"。
    // 负责人这一项从卡片上撤了 —— 它是**会话级**的常量（makeAlarmRecord 从当前登录
    // 打戳），同一次登录里每条报警都是同一个名字，而标题栏右上角那颗角标恒显示的就是
    // 这个姓名；280px 的侧栏里它是纯粹占掉类别名那一行的宽度。要看的人：报警数据页
    // 有负责人列，点开这条的详情框有整份施工信息。
    QVBoxLayout *infoLayout = new QVBoxLayout();
    infoLayout->setSpacing(2);

    const QString event = alarm.isFenceAlarm
        ? (alarm.alarmType == "fence_out" ? QStringLiteral("人员离岗") : QStringLiteral("闯入禁区"))
        : alarm_labels::classNameZh(alarm.className);
    auto *classLabel = new QLabel(event);
    classLabel->setWordWrap(true);
    classLabel->setObjectName("alarmClass");
    infoLayout->addWidget(classLabel);

    QDateTime dt = QDateTime::fromString(alarm.alarmTime, Qt::ISODate);
    QLabel *metaLabel = new QLabel(QString("%1\n摄像头%2")
                                       .arg(dt.toString("HH:mm:ss"))
                                       .arg(alarm.channel + 1));
    metaLabel->setObjectName("alarmChannel");   // 与原来同一档字号/颜色，不新增样式
    infoLayout->addWidget(metaLabel);

    itemLayout->addLayout(infoLayout, 1);

    // 子件一律不吃鼠标：否则点在文字或缩略图上就不会冒到卡片，
    // "整张可点"会变成"只有那圈空白可点"。
    for (QWidget *child : itemWidget->findChildren<QWidget *>()) {
        child->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    }

    items_.insert(alarm.id, itemWidget);
    return itemWidget;
}

// ============================================================================
// eventFilter - 卡片点击 → 打开这条报警的详情
// ============================================================================
// 为什么要自己判位移而不直接认 release：这块侧栏挂了 QScroller 触摸拖动
// （frmMain 构造末尾的 enableTouchScrollAll），一次滑动的收尾同样是落在卡片上的
// MouseButtonRelease —— 不判位移就是"每次滚动列表都弹一个详情框"。
// 阈值 16px ≈ 1.8mm（板上 226PPI），够容指肚的滚动，又远小于一次有意的滑动。
// ============================================================================
bool VideoAlarmWidget::eventFilter(QObject *watched, QEvent *event)
{
    QWidget *card = qobject_cast<QWidget *>(watched);
    if (card) {
        const QMouseEvent *me = static_cast<const QMouseEvent *>(event);
        if (event->type() == QEvent::MouseButtonPress && me->button() == Qt::LeftButton) {
            card->setProperty("pressPos", me->globalPos());
        } else if (event->type() == QEvent::MouseButtonRelease && me->button() == Qt::LeftButton) {
            const QPoint down = card->property("pressPos").toPoint();
            card->setProperty("pressPos", QVariant());
            const QString id = card->property("alarmId").toString();
            if (!id.isEmpty() && (me->globalPos() - down).manhattanLength() <= 16) {
                onAlarmClicked(id);
                return true;   // 这次点击已经被"打开详情"消费掉了
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}

// 卡片点击 → 详情框。三点值得知道：
//   1) 按 id 在**内存窗口**里找（不是库）：卡片本来就来自这份快照，
//      找不到只有一种情况——这条已被裁出最近 1000 条，此时静默返回（不弹错框，
//      现场"点了没反应"通常是这张卡片已经过期了一瞬）。
//   2) dlg 是栈上对象 + exec()：GUI 线程在模态循环里**仍然**会跑防抖定时器，
//      但本面板的 refreshAlarms 会照常被调（本窗体此时仍可见），这是可接受的重复劳动。
//   3) 两条 connect 是本面板与 AlarmManager 之间唯一的写路径：详情框自己不认识
//      AlarmManager，标误报/确认都要经这里回到单例。
void VideoAlarmWidget::onAlarmClicked(const QString &alarmId)
{
    QVector<AlarmRecord> alarms = AlarmManager::instance().alarms();

    AlarmRecord alarm;
    bool found = false;
    for (const auto &a : alarms) {
        if (a.id == alarmId) {
            alarm = a;
            found = true;
            break;
        }
    }
    if (!found) return;

    AlarmDetailDialog dlg(alarm, this);
    connect(&dlg, &AlarmDetailDialog::alarmMarkedFalsePositive, this, [](const QString &id) {
        AlarmManager::instance().markAsFalsePositiveById(id);
    });
    connect(&dlg, &AlarmDetailDialog::alarmAcknowledged, this, [](const QString &id) {
        AlarmManager::instance().acknowledgeAlarmById(id);
    });
    dlg.exec();

    refreshAlarms();
    emit alarmUpdated();
}
