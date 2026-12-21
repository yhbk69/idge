// ============================================================================
// qthelper.cpp - QtHelper 通用静态工具类的实现（声明与逐项说明见 qthelper.h）
// ============================================================================
//
// 【所属模块】src/ui/core。主体是从 blacksoft（feiyangqingyun）框架移植的通用
//   代码，本仓只往里面加过两支真正针对 RK3588 触屏的东西：
//     · 触屏拖动滚动 enableTouchScroll/enableTouchScrollAll + 命中区探针
//       dumpTouchGeometry（档位取值理由都写在各函数上方那一段）；
//     · 文案本地化 localizeMessageBoxButtons / localizeButtonBox /
//       localizeFileDialogLabels + 全局 QEvent::Show 过滤器
//       （口径见同目录 README「文案与按钮顺序（全局口径，两条）」）。
//   改这两支之前先读 README，那里的实测数据是这些参数唯一的出处。
// 【线程】所有函数都只能在 GUI 线程调：它们读 QScreen、改 qApp 的
//   palette/font/styleSheet、给 widget 装事件过滤器或挂 QScroller。
//   唯一与线程无关的是纯计算的那几个（getUuid/getOrCode/getCheckCode/
//   getTimeString/getSizeString/cutString/getRangeValue），但也没人在线程里调。
// 【两条最容易踩的既有约定】
//   1) getStyle() 用 `stream >> line` 逐 **token** 读再 join("\n")，于是
//      `border:1px solid #3d3d4d;` 会被拆成三行、把整条规则打死；
//      blacksoft.css 因此按"尺寸类声明单 token 并排在最前面"写（README 注意事项）。
//      修这个 reader 会一次性点亮全仓几百条已死的声明，属刻意不做。
//   2) setStyle(qssFile) 与 frmMain::initStyle() 都硬编码 qss.mid(20, 7) 取首行
//      背景色，css 首行的 QPalette{background:#RRGGBB;} 格式不可动。
// 【移植遗留】initAll / setSystemDateTime / checkRun / runWithSystem /
//   isVideoCardEnable / initAndroidPermission 等在本目标（Linux + 板子）上零调用
//   或在本平台上退化（checkRun 非 Windows 是**空函数**，不是"返回 true"，
//   所以它给不了单实例保护；isVideoCardEnable 只在 Windows 才真去查），
//   保留只为对照，不等于可用；逐项判据见 README「注意事项」。
// ============================================================================
#include "qthelper.h"
#include <QAbstractSpinBox>
#include <QAbstractScrollArea>
#include <QSlider>
#include <QScrollBar>
#include "theme.h"
#include <QNetworkInterface>
#include <QNetworkProxy>
#include <QWidget>
#include <QAbstractScrollArea>
#include <QScroller>
#include <QScrollerProperties>
#include <QCoreApplication>
#include <QAbstractButton>
#include <QAbstractSpinBox>
#include <QComboBox>
#include <QLineEdit>
#include <QAbstractItemView>
#include <QTableView>
#include <QHeaderView>
#include <QTabBar>
#include <QApplication>
#include <QGuiApplication>
#include <QFontMetrics>
#include <QScreen>
#include <QDialog>
#include <QLabel>
#include <QLayout>
#include <QMessageBox>
#include <QPushButton>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QBoxLayout>
#include <QGridLayout>
#include <QFormLayout>
#include <QDialogButtonBox>
#include <QCheckBox>
#include <QRadioButton>
#include <QSlider>
#include <QSpinBox>
#include <QTextEdit>
#include <QPlainTextEdit>
#include <QListWidget>
#include <QTableWidget>
#include <QKeyEvent>
#include <QCloseEvent>
#include <QTimer>
#include <QFileDialog>
#include <QInputDialog>
#include <QScrollArea>
#include <QDebug>

// 时间戳宏,用于调试输出
#define TIMEMS qPrintable(QTime::currentTime().toString("HH:mm:ss zzz"))

namespace {

// 触屏弹窗统一策略的动态属性名（用属性而不是维护 QDialog* 集合：
// 弹窗大多栈上创建，属性跟着对象一起销毁，不会留下悬空指针）。
const char *const kDlgPrepared = "idgeTouchDialogPrepared";
const char *const kDlgFlags    = "idgeTouchDialogFlagsApplied";
const char *const kDlgDirty    = "idgeTouchDialogDirty";
const char *const kDlgExitKey  = "idgeTouchDialogExitKey";
const char *const kDlgCloseOk  = "idgeTouchDialogCloseAllowed";
const char *const kDlgCompact  = "idgeTouchDialogCompact";

// 历史上 qthelper.cpp 会被不链接 theme.cpp 的离线目标单独编译，所以这里自己拼 QSS。
// 2026-11-27 起主题切换要求确认框/弹窗也跟着换肤，这里改为调 theme::color()；
// 对应地把 src/ui/core/theme.cpp 加进 test_fence_canvas 的源文件表（见 CMakeLists.txt），
// 避免再出现 undefined reference。尺寸仍取 theme.h 的 constexpr，不引入额外依赖。
static QString touchText(const char *c, int px, bool bold = false)
{
    return QString("color:%1;font-size:%2px;%3")
        .arg(theme::color(c))
        .arg(px)
        .arg(bold ? QStringLiteral("font-weight:bold;") : QString());
}

static QString touchButton(const char *bg)
{
    return QString(
               "QPushButton{color:%1;background:%2;border-radius:4px;"
               "min-height:%3px;padding:8px 14px;border:1px solid %4;}"
               "QPushButton:pressed{background:%2;border:2px solid %5;}")
        .arg(theme::color(theme::TEXT), theme::color(bg))
        .arg(theme::TOUCH_PRIMARY_MIN_H)
        .arg(theme::color(theme::BORDER), theme::color(theme::ACCENT));
}

// P0 工地触屏批次：全局二次确认框。QMessageBox 的按钮尺寸由窗口管理器画，
// QSS 管不到（实测 24~28px ≈ 3mm），戴手套点不准；这里手搭大按钮并统一
// theme 令牌，所有 QtHelper::askConfirm() 调用点自动受益，不改业务代码。
class TouchConfirmDialog : public QDialog
{
public:
    TouchConfirmDialog(QWidget *parent, const QString &title, const QString &text,
                       bool defaultCancel)
        : QDialog(parent)
    {
        setWindowTitle(title);
        setModal(true);
        setMinimumWidth(880);
        setProperty(kDlgCompact, true);   // 确认框保持紧凑，不套近全屏尺寸
        setStyleSheet(QString("QDialog{background:%1;color:%2;}")
                          .arg(theme::color(theme::PANEL), theme::color(theme::TEXT)));

        auto *root = new QVBoxLayout(this);
        root->setContentsMargins(28, 24, 28, 24);
        root->setSpacing(20);

        auto *titleLabel = new QLabel(title, this);
        titleLabel->setStyleSheet(touchText(theme::TEXT, theme::FS_PAGE, true));
        root->addWidget(titleLabel);

        auto *body = new QLabel(text, this);
        body->setWordWrap(true);
        body->setStyleSheet(touchText(theme::TEXT_MUTED, theme::FS_CARD));
        root->addWidget(body);

        auto *actions = new QHBoxLayout();
        actions->addStretch();

        QPushButton *cancel = new QPushButton(QStringLiteral("取消"), this);
        QPushButton *ok = new QPushButton(QStringLiteral("确认"), this);
        for (QPushButton *b : {cancel, ok}) {
            b->setMinimumSize(220, theme::TOUCH_PRIMARY_MIN_H + 16);
            b->setStyleSheet(touchButton(b == ok ? theme::BTN_SECONDARY : theme::HOVER));
            actions->addWidget(b);
        }
        connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
        connect(ok, &QPushButton::clicked, this, &QDialog::accept);
        (defaultCancel ? cancel : ok)->setDefault(true);
        root->addLayout(actions);

        // 必须按"触发它的那块屏"居中，而不是 primaryScreen。
        // 调试机上 primary 是外接 HDMI 屏（没有触摸屏），一旦确认框弹过去，
        // 岗位上的人既按不到按钮也按不到标题栏 ×——等于把流程锁死。
        // 无 parent 时退回当前激活窗口；再没有才用主屏。
        setWindowFlags(windowFlags() | Qt::WindowStaysOnTopHint);
        adjustSize();
        QWidget *anchor = parent ? parent : qApp->activeWindow();
        if (anchor) {
            move(anchor->geometry().center() - rect().center());
        } else if (QScreen *screen = QGuiApplication::primaryScreen()) {
            move(screen->availableGeometry().center() - rect().center());
        }
    }
};

}  // namespace

bool QtHelper::useRatio = true;

// ============================================================================
// 触屏拖动滚动（QScroller）
// ============================================================================
//
// 【为什么挂 LeftMouseButtonGesture 而不是 TouchGesture】
// 本机是 X11 + GNOME/mutter，十寸电容屏（goodix-ts）的手指出现在 X 里是
// **合成鼠标指针事件**（X 没有把多点触摸送进 Qt 的 touch 通道；Qt 的 TouchGesture
// 只在 xcb 收到 XI_TouchBegin 时才生成，而这台机子上没有）。
// 更硬的约束是：Qt 5.12 的 QScroller::grabGesture 只接受**单个** gesture type
// （6.x 才有 MouseTouchGesture 这种"两个都收"的枚举）。所以这里必须押在鼠标上，
// 押 TouchGesture 会一个事件都收不到 —— 表现是"挂了就等于没挂"。
// 将来若切到 Wayland/Qt6，唯一要改的就是这一个枚举值。
//
// 【只调四个档，其余留默认】
// 逐个说清为什么是这四个、以及为什么没有第五个：
//   DragStartDistance —— 单位是**米**（头文件注释 "qreal [m]"），本 X server 的
//     resolution 实测 96x96 dpi，所以 0.007m ≈ 26px ≈ 半行(80px 档)。
//     这是 tap（点行/点钮）与 drag（划走）的唯一分界：调小会把戴手套按下时的
//     抖动判成滚动 → "点了没反应，画面还溜走了"；调大要划很远才开始动，手感像黏住。
//     2026-11-27 手套批次从 0.005 抬到 0.007：手套指肚接触面积大、落点抖动更明显，
//     19px 的门槛会吃掉一部分正常点按。
//   AxisLockThreshold —— "atan(|min(dx,dy)|/|max(dx,dy)|)"，与头文件口径一致。
//     从默认 0.5 抬到 0.6：偏纵向（本仓的可滚动区基本都是纵向列表），
//     划得稍微斜一点也锁在纵轴上，不锁的话斜着划会顺带把横向也推走。
//   OvershootPolicy —— 两端都关。回弹要额外重绘，而 GUI 线程刚被 4 路 1080p@30fps
//     占了一部分，不值得为动效吐回帧预算。
//   FrameRate —— 显式 Fps30。惯性滚动是 QScroller 自己在 GUI 线程上跑的定时器，
//     不设这档时它按内部默认帧率发重绘请求；而 GUI 线程同时要扛 4 路 1080p@30fps 的
//     paintGL，滚动期间两边抢同一个线程。压到 30 帧的滑动视觉上已经连续，
//     省下的那半截重绘预算留给视频上屏。
//
// 【刻意没调的那些】MousePressEventDelay / DecelerationFactor / SnapPositionRatio /
// ScrollingCurve 一律留默认，**不要照抄 6.x 的档名**：Qt 5.12 的 QEasingCurve::Type
// 里没有 VelocityMomentum（本机头文件核对过，NCurveTypes 前一个就是 Custom），
// 写"ScrollingCurve = VelocityMomentum"是编不过的。
// ============================================================================
static QScrollerProperties touchScrollerProps()
{
    QScrollerProperties props;
    props.setScrollMetric(QScrollerProperties::DragStartDistance, 0.007);   // ≈26px @96dpi
    props.setScrollMetric(QScrollerProperties::AxisLockThreshold, 0.6);
    props.setScrollMetric(QScrollerProperties::HorizontalOvershootPolicy,
                          QScrollerProperties::OvershootAlwaysOff);
    props.setScrollMetric(QScrollerProperties::VerticalOvershootPolicy,
                          QScrollerProperties::OvershootAlwaysOff);
    props.setScrollMetric(QScrollerProperties::FrameRate, QScrollerProperties::Fps30);
    return props;
}

void QtHelper::enableTouchScroll(QAbstractScrollArea *area)
{
    if (!area) return;
    // scroller 挂在 viewport 上，不是挂在 area 上：拖动事件是从 viewport 收到的
    QWidget *view = area->viewport();
    if (!view) return;
    if (QScroller::hasScroller(view)) return;   // 重复挂会把上一份的 properties 覆盖掉

    QScroller::grabGesture(view, QScroller::LeftMouseButtonGesture);
    // 必须在 grab **之后** set：grabGesture 内部先装了一份默认 properties，
    // 反过来写等于把刚设的值盖掉。
    if (QScroller *scroller = QScroller::scroller(view)) {
        scroller->setScrollerProperties(touchScrollerProps());
    }
}

void QtHelper::enableTouchScrollAll(QWidget *root)
{
    if (!root) return;
    // root 自己也可能就是个 QAbstractScrollArea（整页一个滚动区那种）
    if (QAbstractScrollArea *self = qobject_cast<QAbstractScrollArea *>(root)) {
        enableTouchScroll(self);
    }
    // findChildren 默认递归，会把嵌套在页面里的所有滚动区一次扫完
    const QList<QAbstractScrollArea *> areas = root->findChildren<QAbstractScrollArea *>();
    for (QAbstractScrollArea *area : areas) {
        enableTouchScroll(area);
    }
}

// 面板实测 ≈226PPI（DSI-1 1920x1200 / 10.1" 16:10），工程未开 HiDPI 缩放 ⇒ 逻辑 px == 物理 px。
static constexpr double kPxPerMm = 8.9;

void QtHelper::dumpTouchGeometry(QWidget *root)
{
    if (!root) return;

    // 一行一个控件：类别 身份 WxH 高mm 高度约束。只收"用手指点的件"，
    // 纯展示件（QLabel/QFrame）收进来会把有效行淹掉。
    auto dumpOne = [](QWidget *w, const QString &id) {
        const int h = w->height();
        const int wd = w->width();
        if (h <= 0 || wd <= 0) return;
        // 约束只看 min==max（那才是 setFixedSize）——内联 QSS 打穿皮肤层时，
        // 这里露出来的就是屏幕上真正能给指肚的那几条像素。
        const bool pinned = (w->minimumHeight() == w->maximumHeight());
        const QString cls = QString::fromLatin1(w->metaObject()->className());
        const QString cap = pinned ? QStringLiteral("fixed")
                                   : QStringLiteral("min=%1").arg(w->minimumHeight());
        // 带上**全局坐标**：审计要能反过来用——按中心点合成一次点击，验证触点真落进这个件。
        const QPoint g = w->mapToGlobal(QPoint(0, 0));
        qInfo().noquote() << QStringLiteral("[TOUCH] %1|%2|%3x%4@%5,%6|%7mm|%8")
                                 .arg(cls, id)
                                 .arg(wd).arg(h)
                                 .arg(g.x()).arg(g.y())
                                 .arg(h / kPxPerMm, 0, 'f', 1)
                                 .arg(cap);
    };

    dumpOne(root, QStringLiteral("root"));
    // 顶层窗口全扫：按需 new 的对话框（点名详情、报警详情、识别结果）不少是无父顶层窗，
    // 只扫 root 的子树会整窗漏掉。root 先打，方便按"一次 dump 一块"切分日志。
    QList<QWidget *> tops;
    tops << root;
    for (QWidget *top : QApplication::topLevelWidgets())
        if (top != root && top->isVisible()) tops << top;

    for (QWidget *top : tops) {
        if (top != root) {
            const QString title = top->windowTitle().isEmpty()
                ? QString::fromLatin1(top->metaObject()->className())
                : top->windowTitle();
            dumpOne(top, QStringLiteral("win:") + title);
        }
        if (!top->isVisible()) continue;
        const QList<QWidget *> all = top->findChildren<QWidget *>();
        for (QWidget *w : all) {
        if (!w->isVisible()) continue;              // 可见性含祖先，藏着的面页不算命中区
        if (auto *b = qobject_cast<QAbstractButton *>(w)) {
            QString id = b->objectName();
            if (id.isEmpty()) id = b->text().left(12);
            dumpOne(b, id);
        } else if (auto *tb = qobject_cast<QTabBar *>(w)) {
            dumpOne(tb, tb->objectName().isEmpty() ? QStringLiteral("tabs") : tb->objectName());
        } else if (auto *hv = qobject_cast<QHeaderView *>(w)) {
            // 表头在本仓是**功能件**：报警页点列头弹筛选菜单
            dumpOne(hv, hv->objectName().isEmpty()
                            ? QStringLiteral("header(%1)")
                                      .arg(hv->orientation() == Qt::Horizontal
                                               ? QStringLiteral("h") : QStringLiteral("v"))
                            : hv->objectName());
        } else if (auto *cb = qobject_cast<QComboBox *>(w)) {
            dumpOne(cb, cb->objectName().isEmpty() ? QStringLiteral("combo") : cb->objectName());
        } else if (auto *sb = qobject_cast<QAbstractSpinBox *>(w)) {
            dumpOne(sb, sb->objectName().isEmpty() ? QStringLiteral("spin") : sb->objectName());
        } else if (auto *le = qobject_cast<QLineEdit *>(w)) {
            dumpOne(le, le->objectName().isEmpty() ? QStringLiteral("edit") : le->objectName());
        } else if (auto *iv = qobject_cast<QAbstractItemView *>(w)) {
            // 表格/列表行高：CSS 管不到，只能看 verticalHeader 的 default section size
            if (auto *tv = qobject_cast<QTableView *>(iv)) {
                const int row = tv->verticalHeader()->defaultSectionSize();
                qInfo().noquote() << QStringLiteral("[TOUCH_ROW] %1|%2|row=%3px|%4mm")
                                         .arg(QString::fromLatin1(iv->metaObject()->className()),
                                              iv->objectName())
                                         .arg(row)
                                         .arg(row / kPxPerMm, 0, 'f', 1);
            }
        } else if (qstrcmp(w->metaObject()->className(), "QWidget") == 0
                   && w->layout() && !w->findChildren<QAbstractButton *>().isEmpty()) {
            // 表格 setCellWidget 用的裸容器：Qt 会按它的 sizeHint 居中放进行格，
            // 容器比里面的钮矮时钮就被裁掉下半截（文字切一半就是这个）。
            // 光看按钮几何看不出来，必须把容器一起打出来对。
            dumpOne(w, QStringLiteral("cellbox"));
        }
        }
    }
}

void QtHelper::dumpTextTruncation(QWidget *root)
{
    if (!root) return;

    // 与命中区探针同一口径：只看当前可见的件，顶层窗口全扫（按需 new 的对话框
    // 不少是无父顶层窗）。fontMetrics 用的是控件自己的字体，内联 QSS 写死的字号
    // 也能算准；contentsRect 已扣掉 QSS padding，不用自己再减 14px。
    auto dumpOne = [](QWidget *w, const QString &text, int reserved) {
        if (text.isEmpty() || !w->isVisible()) return;
        const QRect r = w->contentsRect();
        const int avail = r.width() - reserved;
        if (avail <= 0) return;
        const QFontMetrics fm(w->font());
        const int need = fm.horizontalAdvance(text);
        if (need <= avail + 1) return;
        const QString cls = QString::fromLatin1(w->metaObject()->className());
        const QString id = w->objectName().isEmpty() ? text.left(12) : w->objectName();
        qInfo().noquote() << QStringLiteral("[TEXT] %1|%2|need=%3px|avail=%4px|%5")
                                 .arg(cls, id)
                                 .arg(need)
                                 .arg(avail)
                                 .arg(text.left(40));
    };

    QList<QWidget *> tops;
    tops << root;
    for (QWidget *top : QApplication::topLevelWidgets())
        if (top != root && top->isVisible()) tops << top;

    for (QWidget *top : tops) {
        if (!top->isVisible()) continue;
        const QList<QWidget *> all = top->findChildren<QWidget *>();
        for (QWidget *w : all) {
            if (!w->isVisible()) continue;
            if (auto *label = qobject_cast<QLabel *>(w)) {
                if (!label->wordWrap()) dumpOne(w, label->text(), 0);
            } else if (auto *button = qobject_cast<QAbstractButton *>(w)) {
                QString text = button->text();
                text.remove(QLatin1Char('&'));   // 助记符不占宽
                dumpOne(w, text, 0);
            } else if (auto *combo = qobject_cast<QComboBox *>(w)) {
                // 右侧 44px 是 QComboBox::drop-down 的视觉宽度，文字实际可用区要扣掉。
                dumpOne(w, combo->currentText(), 44);
            }
        }
    }
}

// ============================================================================
// 运行期主题换肤
// ============================================================================
void QtHelper::rethemeWidgets(QWidget *root)
{
    const int currentMode = static_cast<int>(theme::mode());
    auto applyTo = [currentMode](QWidget *w) {
        if (!w) return;
        if (w->property("idgeThemeApplied").toBool()
            && w->property("idgeThemeMode").toInt() == currentMode) {
            return;
        }
        const QString inlineStyle = w->styleSheet();
        if (!inlineStyle.isEmpty()) {
            w->setStyleSheet(theme::normalizeStyleSheet(inlineStyle));
        }
        w->setProperty("idgeThemeMode", currentMode);
        w->setProperty("idgeThemeApplied", true);
    };

    if (!root) {
        for (QWidget *top : QApplication::topLevelWidgets()) {
            applyTo(top);
            for (QWidget *child : top->findChildren<QWidget *>())
                applyTo(child);
        }
        return;
    }
    applyTo(root);
    for (QWidget *child : root->findChildren<QWidget *>())
        applyTo(child);
}

namespace {

// 按需 new 的对话框（报警详情、识别结果、OCR 选区等）在切主题之后才第一次 Show，
// 构造时拿到的还是旧主题色。Show 上补一次子树归一化，属性保证只做一遍。
class ThemeShowFilter : public QObject
{
public:
    using QObject::QObject;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() == QEvent::Show) {
            if (QWidget *w = qobject_cast<QWidget *>(watched)) {
                if (!w->property("idgeThemeApplied").toBool()
                    || w->property("idgeThemeMode").toInt() != static_cast<int>(theme::mode())) {
                    QtHelper::rethemeWidgets(w);
                }
            }
        }
        return false;
    }
};

}  // namespace

void QtHelper::installThemeFilter()
{
    static bool installed = false;
    if (installed) return;
    installed = true;
    qApp->installEventFilter(new ThemeShowFilter(qApp));
}

// ============================================================================
// 触屏弹窗统一策略（2026-12-04 确认结论落地）
// ============================================================================
// 背景：弹窗由 mutter 画服务端装饰，右上角三钮实测 24~28px，QSS 管不到；
// 且弹窗数量多、默认尺寸偏小，靠拖边缘放大在触屏上不可行。
//
// 五条确认结论对应的处理：
//  ① 弹窗都在非监控界面，无需考虑遮挡监控 —— 按触发屏可用区预设大尺寸；
//  ② 有未保存修改时，关闭一律二次确认 —— 输入控件用户改动打脏标记，
//     任何「关闭/取消/退出」类按钮与系统关闭请求都先过大按钮确认框；
//  ③ 主窗隐藏三个窗口钮，仅允许「退出登录」—— 见 frmMain::initForm()；
//  ④ 只能通过确认键退出 —— 吞掉 Esc、拦下 QEvent::Close，不实现点遮罩关闭；
//  ⑤ 系统对话框纳入 —— 过滤器作用于所有 QDialog（含静态版 QMessageBox /
//     QFileDialog / QInputDialog），配合 Qt::AA_DontUseNativeDialogs。
//
// 为什么用全局事件过滤器而不是基类：静态版 QMessageBox::information /
// QFileDialog::getOpenFileName / QInputDialog::getText 无法改成子类，靠 Show
// 事件兜底才能一处覆盖全部调用点（与 DefaultTextFilter 同一手法）。
// 为什么用动态属性而不是维护 QDialog* 集合：弹窗多为栈对象，属性随对象销毁。
// ============================================================================
namespace {

constexpr int kTouchDialogBtnW = 220;
constexpr int kTouchDialogBtnH = 106;   // TOUCH_PRIMARY_MIN_H(88) + 上下余量

QRect touchDialogScreenRect(QWidget *anchor)
{
    QPoint p;
    if (anchor) p = anchor->geometry().center();
    else if (QWidget *active = QApplication::activeWindow()) p = active->geometry().center();
    for (QScreen *s : QGuiApplication::screens()) {
        const QRect g = s->availableGeometry();
        if (g.contains(p)) return g;
    }
    QScreen *primary = QGuiApplication::primaryScreen();
    return primary ? primary->availableGeometry() : QRect(0, 0, 1920, 1080);
}

// 弹窗整条 WM 标题栏去掉（含最小化/最大化/关闭三钮）。
// 为什么不是只剥按钮：GNOME/mutter 实测不读 Motif 的 Min/Max 按钮位，
// Qt::Tool 工具窗类型也照样给钮（2026-12-04 用户桌面实证）；mutter 只认
// "整条装饰要不要"。按钮的载体就是标题栏，去掉载体才有确定性。
// 可发现性改由框内内容自证（确认框本身有大标题，表单框字段自解释）。
void applyTouchWindowHints(QDialog *dlg)
{
    Qt::WindowFlags f = dlg->windowFlags();
    f |= Qt::CustomizeWindowHint | Qt::FramelessWindowHint;
    f &= ~(Qt::WindowMinimizeButtonHint | Qt::WindowMaximizeButtonHint
           | Qt::WindowCloseButtonHint | Qt::WindowSystemMenuHint
           | Qt::WindowContextHelpButtonHint);
    dlg->setWindowFlags(f);
}

void applyTouchDialogSize(QDialog *dlg)
{
    if (dlg->property("countScreen").toBool()) {
        auto *screen=dlg->parentWidget() ? QGuiApplication::screenAt(dlg->parentWidget()->window()->frameGeometry().center()) : nullptr;
        if (!screen) screen=QGuiApplication::primaryScreen();
        dlg->setGeometry(screen->geometry());
        dlg->setWindowState(Qt::WindowFullScreen);
        return;
    }
    if (dlg->property(kDlgCompact).toBool()) return;   // 二次确认框保持紧凑
    QWidget *anchor = dlg->parentWidget() ? dlg->parentWidget()->window()
                                          : QApplication::activeWindow();
    const QRect avail = touchDialogScreenRect(anchor);
    QSize want(avail.width() * 88 / 100, avail.height() * 88 / 100);
    want = want.boundedTo(QSize(1600, 1000)).expandedTo(QSize(1000, 660));
    dlg->setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);   // 解开 initDialog 的 setFixedSize
    // 高度上限要给 WM 标题栏留位：策略按"客户区 == 窗口框"居中，标题栏（实测 30~40px）
    // 会把底部再顶出屏幕一截——弹窗的「确定/取消」正是被这样截掉的。
    static const int kTitleBarReserve = 50;
    const QSize cap(avail.width(), qMax(200, avail.height() - kTitleBarReserve));
    const QSize target = dlg->size().expandedTo(want).boundedTo(cap);
    dlg->resize(target);
    // 锁死在预设大尺寸：mutter 一类 WM 不看 Motif 按钮 hints，"可缩放"就会给出
    // 最小化/最大化钮；固定尺寸窗口在这些 WM 上三钮全消，与 applyTouchWindowHints
    // 的 flags 剥离双保险。触屏口径本就不靠拖窗改尺寸。
    dlg->setFixedSize(target);
    dlg->move(avail.topLeft() + QPoint((avail.width() - target.width()) / 2,
                                       (avail.height() - target.height()) / 2));
}

// 弹窗内一颗按钮都没有时补一颗大号「关闭」，保证永远有显式出口。
// 绝大多数弹窗自带按钮，由全局 QSS 统一放大，不重复注入。
void ensureTouchExitKey(QDialog *dlg)
{
    for (QPushButton *b : dlg->findChildren<QPushButton *>())
        if (!b->text().trimmed().isEmpty()) return;

    auto *close = new QPushButton(QStringLiteral("关闭"), dlg);
    close->setObjectName(QStringLiteral("idgeTouchDialogClose"));
    close->setMinimumSize(kTouchDialogBtnW, kTouchDialogBtnH);
    close->setStyleSheet(touchButton(theme::BTN_SECONDARY));
    close->setProperty(kDlgExitKey, true);
    QObject::connect(close, &QPushButton::clicked, dlg, &QDialog::reject);

    QLayout *lay = dlg->layout();
    if (auto *box = qobject_cast<QBoxLayout *>(lay)) {
        box->addWidget(close);
    } else if (auto *grid = qobject_cast<QGridLayout *>(lay)) {
        grid->addWidget(close, grid->rowCount(), 0, 1, qMax(1, grid->columnCount()));
    } else if (auto *form = qobject_cast<QFormLayout *>(lay)) {
        form->addRow(close);
    } else {
        auto *v = new QVBoxLayout(dlg);
        v->addStretch(1);
        v->addWidget(close, 0, Qt::AlignRight);
    }
}

// 脏标记只接「用户动作」信号：textEdited / activated / clicked / sliderMoved，
// 避开构造期与刷新时的程序化赋值。连线发生在 Show 之后，进一步避开初始灌值。
void wireDirtySignals(QDialog *dlg)
{
    auto mark = [dlg]() { dlg->setProperty(kDlgDirty, true); };
    for (QLineEdit *w : dlg->findChildren<QLineEdit *>())
        QObject::connect(w, &QLineEdit::textEdited, dlg, [mark](const QString &) { mark(); });
    for (QComboBox *w : dlg->findChildren<QComboBox *>())
        QObject::connect(w, QOverload<int>::of(&QComboBox::activated), dlg,
                         [mark](int) { mark(); });
    for (QCheckBox *w : dlg->findChildren<QCheckBox *>())
        QObject::connect(w, &QCheckBox::clicked, dlg, [mark](bool) { mark(); });
    for (QRadioButton *w : dlg->findChildren<QRadioButton *>())
        QObject::connect(w, &QRadioButton::clicked, dlg, [mark](bool) { mark(); });
    for (QSpinBox *w : dlg->findChildren<QSpinBox *>())
        QObject::connect(w, QOverload<int>::of(&QSpinBox::valueChanged), dlg,
                         [mark](int) { mark(); });
    for (QDoubleSpinBox *w : dlg->findChildren<QDoubleSpinBox *>())
        QObject::connect(w, QOverload<double>::of(&QDoubleSpinBox::valueChanged), dlg,
                         [mark](double) { mark(); });
    for (QTextEdit *w : dlg->findChildren<QTextEdit *>())
        QObject::connect(w, &QTextEdit::textChanged, dlg, [mark]() { mark(); });
    for (QPlainTextEdit *w : dlg->findChildren<QPlainTextEdit *>())
        QObject::connect(w, &QPlainTextEdit::textChanged, dlg, [mark]() { mark(); });
    for (QSlider *w : dlg->findChildren<QSlider *>())
        QObject::connect(w, &QSlider::sliderMoved, dlg, [mark](int) { mark(); });
    for (QListWidget *w : dlg->findChildren<QListWidget *>())
        QObject::connect(w, &QListWidget::itemChanged, dlg,
                         [mark](QListWidgetItem *) { mark(); });
    for (QTableWidget *w : dlg->findChildren<QTableWidget *>())
        QObject::connect(w, &QTableWidget::cellChanged, dlg,
                         [mark](int, int) { mark(); });
}

QDialog *touchDialogFor(QObject *watched)
{
    QWidget *w = qobject_cast<QWidget *>(watched);
    if (!w) return nullptr;
    QDialog *dlg = qobject_cast<QDialog *>(w->window());
    return (dlg && dlg->property(kDlgPrepared).toBool()) ? dlg : nullptr;
}

bool isTouchExitButton(QAbstractButton *btn)
{
    if (btn->property(kDlgExitKey).toBool()) return true;
    if (auto *box = qobject_cast<QDialogButtonBox *>(btn->parent())) {
        const auto role = box->buttonRole(btn);
        if (role == QDialogButtonBox::RejectRole || role == QDialogButtonBox::NoRole)
            return true;
    }
    const QString t = btn->text();
    static const QStringList words = {
        QStringLiteral("取消"), QStringLiteral("关闭"), QStringLiteral("退出"),
        QStringLiteral("返回"), QStringLiteral("放弃"), QStringLiteral("否"),
        QStringLiteral("Cancel"), QStringLiteral("Close"), QStringLiteral("Back")};
    for (const QString &w : words)
        if (t.contains(w, Qt::CaseInsensitive)) return true;
    return false;
}

// 一律二次确认：脏弹窗的任何关闭尝试都先过大按钮确认框，默认落「取消」。
// 返回 false 表示本次点击要被吞掉；确认动作异步投递，避免在事件过滤器里开嵌套模态循环。
// 确认通过后置 kDlgCloseOk 并由代码执行 reject()；每次 Show 会重置，复用弹窗不受影响。
bool allowDialogExit(QDialog *dlg)
{
    if (dlg->property(kDlgCloseOk).toBool()) return true;
    if (!dlg->property(kDlgDirty).toBool()) {
        dlg->setProperty(kDlgCloseOk, true);
        return true;
    }
    QTimer::singleShot(0, dlg, [dlg]() {
        if (!dlg || dlg->property(kDlgCloseOk).toBool()) return;
        if (QtHelper::askConfirm(dlg, QStringLiteral("未保存的修改"),
                                 QStringLiteral("有未保存的修改，确认放弃并关闭吗？"), true)
            != QMessageBox::Ok) {
            return;   // 留在弹窗里，脏标记不清
        }
        dlg->setProperty(kDlgCloseOk, true);
        dlg->reject();
    });
    return false;
}

class TouchDialogPolicyFilter : public QObject
{
public:
    using QObject::QObject;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        // Apply to dynamically created tables, popup lists and nested scroll areas too.
        if (event->type()==QEvent::Show) {
            if (auto *area=qobject_cast<QAbstractScrollArea *>(watched)) {
                area->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
                area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            }
        }
        if (event->type()==QEvent::Wheel &&
            (qobject_cast<QAbstractSpinBox *>(watched) || qobject_cast<QSlider *>(watched)
             || qobject_cast<QComboBox *>(watched))) {
            auto *widget=static_cast<QWidget *>(watched);
            for (auto *parent=widget;parent;parent=parent->parentWidget()) {
                if (parent->objectName()=="pageSettings") {
                    event->ignore();
                    return true;
                }
            }
        }
        switch (event->type()) {
        case QEvent::Polish: {
            // 在窗口首次显示前改 flags，不会触发 hide/show 重入
            QDialog *dlg = qobject_cast<QDialog *>(watched);
            if (dlg && !dlg->property(kDlgFlags).toBool()) {
                dlg->setProperty(kDlgFlags, true);
                applyTouchWindowHints(dlg);
            }
            return false;
        }
        case QEvent::Show: {
            QDialog *dlg = qobject_cast<QDialog *>(watched);
            if (!dlg) return false;
            // 提示类弹窗保持紧凑：文字短、控件少，撑到近全屏反而降低可读性
            if (qobject_cast<QMessageBox *>(dlg) && !dlg->property(kDlgCompact).toBool())
                dlg->setProperty(kDlgCompact, true);
            if (!dlg->property(kDlgFlags).toBool()) {
                // Polish 未送达时的兜底。setWindowFlags 会连带 hide，
                // 所以要显式补一次 show()，保证弹窗不会消失。
                dlg->setProperty(kDlgFlags, true);
                applyTouchWindowHints(dlg);
                if (!dlg->isVisible()) dlg->show();
            }
            dlg->setProperty(kDlgDirty, false);
            dlg->setProperty(kDlgCloseOk, false);
            if (!dlg->property(kDlgPrepared).toBool()) {
                dlg->setProperty(kDlgPrepared, true);
                applyTouchDialogSize(dlg);
                ensureTouchExitKey(dlg);
                if (!dlg->property("countScreen").toBool()) wireDirtySignals(dlg);
                QtHelper::enableTouchScrollAll(dlg);
            }
            return false;
        }
        case QEvent::Close: {
            // 窗口管理器发起的 × / Alt+F4（spontaneous）一律吞掉：确认结论④
            // 「只能通过确认键退出」，系统装饰不再提供第二条出口。三钮已隐藏，
            // 这里只是把 Alt+F4 之类的残余途径也封死。
            // 程序内部 close()（非 spontaneous）放行，保留各 Dialog 自己
            // closeEvent() 里的收尾，如 CaptureDialog 删除抓拍文件。
            QCloseEvent *ce = static_cast<QCloseEvent *>(event);
            if (!ce->spontaneous()) return false;
            QDialog *dlg = qobject_cast<QDialog *>(watched);
            if (!dlg || !dlg->property(kDlgPrepared).toBool()) return false;
            ce->ignore();
            return true;
        }
        case QEvent::KeyPress: {
            QKeyEvent *ke = static_cast<QKeyEvent *>(event);
            QDialog *dlg = touchDialogFor(watched);
            if (!dlg) return false;
            if (ke->key() == Qt::Key_Escape) return true;   // 吞掉 Esc
            if (ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter
                || ke->key() == Qt::Key_Space) {
                QAbstractButton *btn = qobject_cast<QAbstractButton *>(watched);
                if (btn && isTouchExitButton(btn) && !allowDialogExit(dlg))
                    return true;
            }
            return false;
        }
        case QEvent::MouseButtonPress: {
            // 触屏在本机是合成鼠标事件，拦下 Press 即可阻止 clicked 发出
            QDialog *dlg = touchDialogFor(watched);
            if (!dlg) return false;
            QAbstractButton *btn = qobject_cast<QAbstractButton *>(watched);
            if (btn && isTouchExitButton(btn) && !allowDialogExit(dlg))
                return true;
            return false;
        }
        default:
            return false;
        }
    }
};

}  // namespace

void QtHelper::installTouchDialogPolicy()
{
    static bool installed = false;
    if (installed) return;
    installed = true;
    qApp->installEventFilter(new TouchDialogPolicyFilter(qApp));
}

void QtHelper::markTouchDialogCompact(QDialog *dlg)
{
    dlg->setProperty(kDlgCompact, true);
}

// ============================================================================
// 屏幕信息相关
// ============================================================================

// 获取所有屏幕区域
// full: true返回所有屏幕拼接的虚拟区域, false返回各屏幕独立区域
QList<QRect> QtHelper::getScreenRects(bool available, bool full)
{
    QRect rect;
    QList<QRect> rects;
#if (QT_VERSION >= QT_VERSION_CHECK(5,0,0))
    // Qt5及以上使用QScreen获取屏幕信息
    QList<QScreen *> screens = qApp->screens();
    int screenCount = screens.count();
    for (int i = 0; i < screenCount; ++i) {
        QScreen *screen = screens.at(i);
        if (full) {
            // virtualGeometry返回所有屏幕拼接后的虚拟区域
            rect = (available ? screen->availableVirtualGeometry() : screen->virtualGeometry());
        } else {
            // geometry返回单个屏幕区域
            rect = (available ? screen->availableGeometry() : screen->geometry());
        }

        // 根据设备像素比缩放宽高(处理高分屏)
        qreal ratio = (QtHelper::useRatio ? screen->devicePixelRatio() : 1);
        rect.setWidth(rect.width() * ratio);
        rect.setHeight(rect.height() * ratio);
        rects << rect;
    }
#else
    // Qt4使用QDesktopWidget获取屏幕信息
    QDesktopWidget *desk = qApp->desktop();
    int screenCount = desk->screenCount();
    for (int i = 0; i < screenCount; ++i) {
        if (full) {
            rect = (available ? desk->geometry() : desk->geometry());
        } else {
            rect = (available ? desk->availableGeometry(i) : desk->screenGeometry(i));
        }

        rects << rect;
    }
#endif
    return rects;
}

// 获取当前鼠标所在屏幕的索引号
int QtHelper::getScreenIndex()
{
    int screenIndex = 0;
    // 获取所有屏幕区域(非可用区域,用于精确判断)
    QList<QRect> rects = getScreenRects(false);
    int count = rects.count();
    for (int i = 0; i < count; ++i) {
        // 判断鼠标光标当前位置是否在第i个屏幕区域内
        QPoint pos = QCursor::pos();
        if (rects.at(i).contains(pos)) {
            screenIndex = i;
            break;
        }
    }

    return screenIndex;
}

// 获取当前鼠标所在屏幕的区域
QRect QtHelper::getScreenRect(bool available, bool full)
{
    int screenIndex = getScreenIndex();
    QList<QRect> rects = getScreenRects(available, full);
    return rects.at(screenIndex);
}

// 获取屏幕缩放系数(DPI/96)
// index=-1表示自动获取鼠标所在屏幕
qreal QtHelper::getScreenRatio(int index, bool devicePixel)
{
    qreal ratio = 1.0;
    // 自动获取当前鼠标所在屏幕索引
    int screenIndex = (index == -1 ? getScreenIndex() : index);
#if (QT_VERSION >= QT_VERSION_CHECK(5,5,0))
    QScreen *screen = qApp->screens().at(screenIndex);
    if (devicePixel) {
        // 设备像素比(需开启AA_EnableHighDpiScaling)
        ratio = screen->devicePixelRatio() * 96;
    } else {
        // 逻辑DPI值
        ratio = screen->logicalDotsPerInch();
    }
#else
    // Qt4不支持动态识别缩放变化
    ratio = qApp->desktop()->screen(screenIndex)->logicalDpiX();
#endif
    // 除以96得到缩放倍数(1.0表示100%)
    return ratio / 96;
}

// 矫正窗口区域使其居中显示在当前屏幕
QRect QtHelper::checkCenterRect(QRect &rect, bool available)
{
    QRect deskRect = QtHelper::getScreenRect(available);
    int formWidth = rect.width();
    int formHeight = rect.height();
    int deskWidth = deskRect.width();
    int deskHeight = deskRect.height();
    // 计算居中位置(水平居中 + 垂直居中)
    int formX = deskWidth / 2 - formWidth / 2 + deskRect.x();
    int formY = deskHeight / 2 - formHeight / 2;
    rect = QRect(formX, formY, formWidth, formHeight);
    return deskRect;
}

// 获取桌面宽度
int QtHelper::deskWidth()
{
    return getScreenRect().width();
}

// 获取桌面高度
int QtHelper::deskHeight()
{
    return getScreenRect().height();
}

// 获取桌面尺寸
QSize QtHelper::deskSize()
{
    return getScreenRect().size();
}

// ============================================================================
// 窗口居中显示
// ============================================================================

// 居中显示的参照窗体(为0则以桌面为参照)
QWidget *QtHelper::centerBaseForm = 0;

// 将窗体居中显示
void QtHelper::setFormInCenter(QWidget *form)
{
    int formWidth = form->width();
    int formHeight = form->height();

    // centerBaseForm为空时以桌面屏幕为参照,否则以参照窗体为参照
    QRect rect;
    if (centerBaseForm == 0) {
        rect = getScreenRect();
    } else {
        rect = centerBaseForm->geometry();
    }

    int deskWidth = rect.width();
    int deskHeight = rect.height();
    // 计算居中坐标并移动窗体
    QPoint movePoint(deskWidth / 2 - formWidth / 2 + rect.x(), deskHeight / 2 - formHeight / 2 + rect.y());
    form->move(movePoint);
}

// 显示窗体并居中,若超出屏幕分辨率则最大化
void QtHelper::showForm(QWidget *form)
{
    setFormInCenter(form);
    form->show();

    // 窗体尺寸超出屏幕时自动最大化
    if (form->width() + 20 > deskWidth() || form->height() + 50 > deskHeight()) {
        QMetaObject::invokeMethod(form, "showMaximized", Qt::QueuedConnection);
    }
}

// ============================================================================
// 程序路径信息
// ============================================================================

// 获取程序名称(不含路径和扩展名)
// 使用static缓存,仅首次调用时获取
QString QtHelper::appName()
{
    static QString name;
    if (name.isEmpty()) {
        name = qApp->applicationFilePath();
        // 过滤安卓路径中的架构后缀(如_armeabi-v7a/_arm64-v8a)
        QStringList list = name.split("/");
        name = list.at(list.count() - 1).split(".").at(0);
        name.replace("_armeabi-v7a", "");
        name.replace("_arm64-v8a", "");
    }

    return name;
}

// 获取程序所在目录路径
// 安卓平台返回外部存储下的应用专属目录
QString QtHelper::appPath()
{
    static QString path;
    if (path.isEmpty()) {
#ifdef Q_OS_ANDROID
        // 安卓默认外部存储根目录
        path = "/storage/emulated/0";
        // 加上程序名作为子目录,前加0方便排序
        path = path + "/0" + appName();
#else
        path = qApp->applicationDirPath();
#endif
    }

    return path;
}

// 从argv获取程序路径和名称(支持中文路径)
void QtHelper::getCurrentInfo(char *argv[], QString &path, QString &name)
{
    // fromLocal8Bit确保中文路径正常处理
    QString argv0 = QString::fromLocal8Bit(argv[0]);
    QFileInfo file(argv0);
    path = file.path();
    name = file.baseName();
}

// 从ini配置文件逐行读取指定key的值
QString QtHelper::getIniValue(const QString &fileName, const QString &key)
{
    QString value;
    QFile file(fileName);
    if (file.open(QFile::ReadOnly | QFile::Text)) {
        while (!file.atEnd()) {
            QString line = file.readLine();
            // 查找以key开头的行
            if (line.startsWith(key)) {
                line = line.replace("\n", "");
                line = line.trimmed();
                // 按等号分割取最后一个值
                value = line.split("=").last();
                break;
            }
        }
    }
    return value;
}

// 从程序目录下的ini文件读取配置值
QString QtHelper::getIniValue(char *argv[], const QString &key, const QString &dir, const QString &file)
{
    QString path, name;
    QtHelper::getCurrentInfo(argv, path, name);
    // 支持指定文件名(防止程序重命名后找不到配置)
    if (!file.isEmpty()) {
        name = file;
    }

    QString fileName = QString("%1/%2%3.ini").arg(path).arg(dir).arg(name);
    return getIniValue(fileName, key);
}

// ============================================================================
// 网络相关
// ============================================================================

// 获取本机所有IPv4网卡地址(过滤虚拟网卡)
QStringList QtHelper::getLocalIPs()
{
    static QStringList ips;
    if (ips.count() == 0) {
#ifdef Q_OS_WASM
        // WebAssembly环境只返回本地回环地址
        ips << "127.0.0.1";
#else
        QList<QNetworkInterface> netInterfaces = QNetworkInterface::allInterfaces();
        foreach (QNetworkInterface netInterface, netInterfaces) {
            // 过滤VMware和Npcap等虚拟网卡
            QString humanReadableName = netInterface.humanReadableName().toLower();
            if (humanReadableName.startsWith("vmware network adapter") || humanReadableName.startsWith("npcap loopback adapter")) {
                continue;
            }

            // 只保留已启用且正在运行的网络接口
            bool flag = (netInterface.flags() == (QNetworkInterface::IsUp | QNetworkInterface::IsRunning | QNetworkInterface::CanBroadcast | QNetworkInterface::CanMulticast));
            if (!flag) {
                continue;
            }

            QList<QNetworkAddressEntry> addrs = netInterface.addressEntries();
            foreach (QNetworkAddressEntry addr, addrs) {
                // 只取IPv4地址
                if (addr.ip().protocol() != QAbstractSocket::IPv4Protocol) {
                    continue;
                }

                QString ip4 = addr.ip().toString();
                // 排除本地回环地址
                if (ip4 != "127.0.0.1") {
                    ips << ip4;
                }
            }
        }
#endif
    }

    return ips;
}

// 初始化下拉框并填充网卡地址列表
// local127: 是否包含127.0.0.1
void QtHelper::initLocalIPs(QComboBox *cbox, const QString &defaultIP, bool local127)
{
    QStringList ips;
    if (local127) {
        ips << "127.0.0.1";
    }

    // 追加所有本机网卡地址
    ips << QtHelper::getLocalIPs();

    // 默认IP不在列表中则取第一个
    QString ip = defaultIP;
    if (ips.count() > 0) {
        ip = ips.contains(ip) ? ip : ips.first();
    }

    // 设置下拉框当前项
    int index = ips.indexOf(ip);
    cbox->addItems(ips);
    cbox->setCurrentIndex(index < 0 ? 0 : index);

    // 如果有可编辑文本框,同步设置文本值
    if (cbox->lineEdit()) {
        cbox->lineEdit()->setText(ip);
    }
}

// ============================================================================
// 颜色相关
// ============================================================================

// 预定义颜色集合(延迟初始化)
QList<QColor> QtHelper::colors = QList<QColor>();

// 获取预定义颜色列表
QList<QColor> QtHelper::getColorList()
{
    if (colors.count() == 0) {
        // 15种预定义颜色,可自行扩展
        colors << QColor(0, 176, 180) << QColor(0, 113, 193) << QColor(255, 192, 0);
        colors << QColor(72, 103, 149) << QColor(185, 87, 86) << QColor(0, 177, 125);
        colors << QColor(214, 77, 84) << QColor(71, 164, 233) << QColor(34, 163, 169);
        colors << QColor(59, 123, 156) << QColor(162, 121, 197) << QColor(72, 202, 245);
        colors << QColor(0, 150, 121) << QColor(111, 9, 176) << QColor(250, 170, 20);
    }

    return colors;
}

// 获取颜色名称列表(#RRGGBB格式)
QStringList QtHelper::getColorNames()
{
    QList<QColor> colors = getColorList();
    QStringList colorNames;
    foreach (QColor color, colors) {
        colorNames << color.name();
    }
    return colorNames;
}

// 随机获取一个预定义颜色
QColor QtHelper::getRandColor()
{
    QList<QColor> colors = getColorList();
    // getRandValue生成包含两端的随机索引
    int index = getRandValue(0, colors.count(), true);
    return colors.at(index);
}

// ============================================================================
// 随机数相关
// ============================================================================

// 初始化随机数种子(基于当前时间的毫秒和秒)
void QtHelper::initRand()
{
    QTime t = QTime::currentTime();
    srand(t.msec() + t.second() * 1000);
}

// 获取指定范围内的随机浮点数
float QtHelper::getRandFloat(float min, float max)
{
    double diff = fabs(max - min);
    // 生成0.0~1.0之间的随机比例
    double value = (double)(rand() % 100) / 100;
    value = min + value * diff;
    return value;
}

// 获取指定范围内的随机整数
// contansMin/contansMax控制是否包含边界值
double QtHelper::getRandValue(int min, int max, bool contansMin, bool contansMax)
{
    int value;
#if (QT_VERSION <= QT_VERSION_CHECK(5,10,0))
    // Qt5.10及以下使用rand()
    // 通用公式: a + rand() % n (a为起始值,n为范围)
    if (contansMin) {
        if (contansMax) {
            // [min, max] 包含两端
            value = min + 0 + (rand() % (max - min + 1));
        } else {
            // [min, max) 包含最小值
            value = min + 0 + (rand() % (max - min + 0));
        }
    } else {
        if (contansMax) {
            // (min, max] 包含最大值
            value = min + 1 + (rand() % (max - min + 0));
        } else {
            // (min, max) 不包含两端
            value = min + 1 + (rand() % (max - min - 1));
        }
    }
#else
    // Qt5.10+使用QRandomGenerator
    if (contansMin) {
        if (contansMax) {
            value = QRandomGenerator::global()->bounded(min + 0, max + 1);
        } else {
            value = QRandomGenerator::global()->bounded(min + 0, max + 0);
        }
    } else {
        if (contansMax) {
            value = QRandomGenerator::global()->bounded(min + 1, max + 1);
        } else {
            value = QRandomGenerator::global()->bounded(min + 1, max + 0);
        }
    }
#endif
    return value;
}

// 在指定中心点周围生成随机经纬度点集合
// dotLng/dotLat: 经度/纬度方向的最大偏移量
QStringList QtHelper::getRandPoint(int count, float mainLng, float mainLat, float dotLng, float dotLat)
{
    QStringList points;
    for (int i = 0; i < count; ++i) {
#if (QT_VERSION >= QT_VERSION_CHECK(5,10,0))
        // Qt5.10+使用QRandomGenerator
        float lngx = QRandomGenerator::global()->bounded(dotLng);
        float latx = QRandomGenerator::global()->bounded(dotLat);
#else
        // Qt4/5.9使用自定义随机函数,偏移量在1%~100%之间
        float lngx = getRandFloat(dotLng / 100, dotLng);
        float latx = getRandFloat(dotLat / 100, dotLat);
#endif
        // 精度转为8位小数的字符串
        QString lng2 = QString::number(mainLng + lngx, 'f', 8);
        QString lat2 = QString::number(mainLat + latx, 'f', 8);
        QString point = QString("%1,%2").arg(lng2).arg(lat2);
        points << point;
    }

    return points;
}

// 根据旧范围值映射到新范围值(线性映射)
int QtHelper::getRangeValue(int oldMin, int oldMax, int oldValue, int newMin, int newMax)
{
    return (((oldValue - oldMin) * (newMax - newMin)) / (oldMax - oldMin)) + newMin;
}

// ============================================================================
// 通用工具
// ============================================================================

// 生成UUID字符串(去掉花括号)
QString QtHelper::getUuid()
{
    QString uuid = QUuid::createUuid().toString();
    uuid.replace("{", "");
    uuid.replace("}", "");
    return uuid;
}

// 校验目录路径,不存在则创建
// 支持相对路径(./开头或纯相对路径)
QString QtHelper::checkPath(const QString &dirName)
{
    QString path = dirName;
    // ./开头的相对路径转换为基于appPath的完整路径
    if (path.startsWith("./")) {
        path.replace(".", "");
        path = QtHelper::appPath() + path;
    } else if (!path.startsWith("/") && !path.contains(":/")) {
        // 纯相对路径也补全为完整路径
        path = QtHelper::appPath() + "/" + path;
    }

    // 目录不存在时递归创建
    QDir dir(path);
    if (!dir.exists()) {
        dir.mkpath(path);
    }

    return path;
}

// 将相对路径转换为完整路径
QString QtHelper::checkFile(const QString &fileName)
{
    QString name = fileName;
    if (name.startsWith("./")) {
        name = QtHelper::appPath() + name.mid(1, name.length());
    }

    return name;
}

// 通用延时函数
// exec=true: 阻塞式延时(主线程会卡住)
// exec=false: 事件循环式延时(不卡界面)
void QtHelper::sleep(int msec, bool exec)
{
    if (msec <= 0) {
        return;
    }

    if (exec) {
#if (QT_VERSION >= QT_VERSION_CHECK(5,0,0))
        // Qt5+使用QThread::msleep阻塞延时
        QThread::msleep(msec);
#else
        // Qt4使用事件循环轮询方式延时
        QTime endTime = QTime::currentTime().addMSecs(msec);
        while (QTime::currentTime() < endTime) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
        }
#endif
    } else {
        // 使用QEventLoop实现非阻塞延时
        QEventLoop loop;
        QTimer::singleShot(msec, &loop, SLOT(quit()));
        loop.exec();
    }
}

// 检查程序是否已运行(通过共享内存实现,仅Windows)
void QtHelper::checkRun()
{
#ifdef Q_OS_WIN
    // 延时1秒等待前一个实例释放共享内存
    QtHelper::sleep(1000);
    // 以程序名为共享内存key
    static QSharedMemory mem(QtHelper::appName());
    // create失败说明共享内存已存在,程序已在运行
    if (!mem.create(1)) {
        QtHelper::showMessageBoxError("程序已运行, 软件将自动关闭!", 5, true);
        exit(0);
    }
#endif
}

// ============================================================================
// 样式/字体/编码
// ============================================================================

// 设置Qt内置样式
void QtHelper::setStyle()
{
    // Qt5+使用Fusion风格,Qt4使用Cleanlooks风格
#if (QT_VERSION >= QT_VERSION_CHECK(5,0,0))
    qApp->setStyle("Fusion");
#else
    qApp->setStyle("Cleanlooks");
#endif

    // 设置窗口背景色
    QPalette palette;
    palette.setBrush(QPalette::Window, QColor("#F0F0F0"));
    //qApp->setPalette(palette);
}

// 加载自定义字体文件
// 如果字体已存在则不重复加载
QFont QtHelper::addFont(const QString &fontFile, const QString &fontName)
{
    QFontDatabase fontDb;
    // 检查字体是否已注册
    if (!fontDb.families().contains(fontName)) {
        int fontId = fontDb.addApplicationFont(fontFile);
        QStringList listName = fontDb.applicationFontFamilies(fontId);
        if (listName.count() == 0) {
            qDebug() << QString("load %1 error").arg(fontName);
        }
    }

    // 创建字体对象并禁用字体提示(提高渲染质量)
    QFont font;
    if (fontDb.families().contains(fontName)) {
        font = QFont(fontName);
#if (QT_VERSION >= QT_VERSION_CHECK(4,8,0))
        font.setHintingPreference(QFont::PreferNoHinting);
#endif
    }

    return font;
}

// 设置全局字体(自动适配各平台)
void QtHelper::setFont(int fontSize)
{
    // Android和WebAssembly需要手动加载中文字体
#if (defined Q_OS_ANDROID) || (defined Q_OS_WASM)
    QString fontFile = ":/font/DroidSansFallback.ttf";
    QString fontName = "Droid Sans Fallback";
    qApp->setFont(addFont(fontFile, fontName));
    return;
#endif

    // ARM 强制大字号（25px）已移除：1080p 屏下与页面 px 覆盖冲突导致字号混乱，
    // 现由调用方显式传入统一基础字号（main.cpp setFont(16)）

    QStringList preferredFonts;
#ifdef Q_OS_WIN
    // Windows优先字体列表
    preferredFonts << "Microsoft YaHei" << "SimHei" << "SimSun";
#elif defined(Q_OS_MAC)
    // macOS优先字体列表
    preferredFonts << "PingFang SC" << "Heiti SC" << "STHeiti";
#else
    // Linux: 先尝试从本地文件加载字体
    QStringList localFontFiles;
    localFontFiles << "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc";
    localFontFiles << "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf";

    QString fontFile;
    for (const QString &f : localFontFiles) {
        if (QFile::exists(f)) {
            fontFile = f;
            break;
        }
    }

    if (!fontFile.isEmpty()) {
        QFontDatabase fontDb;
        int fontId = fontDb.addApplicationFont(fontFile);
        QStringList families = fontDb.applicationFontFamilies(fontId);
        if (!families.isEmpty()) {
            QFont font(families.first());
            font.setPixelSize(fontSize);
#if (QT_VERSION >= QT_VERSION_CHECK(4,8,0))
            font.setHintingPreference(QFont::PreferNoHinting);
#endif
            qApp->setFont(font);
            return;
        }
    }

    // Linux备选字体列表
    preferredFonts << "Noto Sans CJK SC" << "Noto Sans SC"
                   << "Source Han Sans SC" << "WenQuanYi Micro Hei"
                   << "AR PL UMing CN" << "AR PL UKai CN"
                   << "Droid Sans Fallback";
#endif

    // 从系统已安装字体中查找第一个匹配的
    QString family;
    QFontDatabase db;
    for (const QString &f : preferredFonts) {
        if (db.families().contains(f)) {
            family = f;
            break;
        }
    }
    // 没有匹配字体则使用系统默认字体
    if (family.isEmpty()) {
        family = qApp->font().family();
    }

    QFont font;
    font.setFamily(family);
    font.setPixelSize(fontSize);
    qApp->setFont(font);
}

// 设置文本编码(默认UTF-8)
void QtHelper::setCode(bool utf8)
{
    QTextCodec *codec = QTextCodec::codecForName("utf-8");
#if (QT_VERSION < QT_VERSION_CHECK(5,0,0))
    // Qt4需要设置C字符串和Tr函数的编码
    QTextCodec::setCodecForCStrings(codec);
    QTextCodec::setCodecForTr(codec);
#endif

    // setCodecForLocale会影响toLocal8Bit函数的返回值
    if (utf8) {
        QTextCodec::setCodecForLocale(codec);
    }
}

// 加载翻译文件(.qm)
void QtHelper::setTranslator(const QString &qmFile)
{
    // 文件不存在则跳过
    if (!QFile(qmFile).exists()) {
        return;
    }

    QTranslator *translator = new QTranslator(qApp);
    if (translator->load(qmFile)) {
        qApp->installTranslator(translator);
    }
}

// ============================================================================
// Android权限相关
// ============================================================================

// Android头文件包含(Qt5和Qt6路径不同)
#ifdef Q_OS_ANDROID
#if (QT_VERSION < QT_VERSION_CHECK(6,0,0))
#include <QtAndroidExtras>
#else
// Qt6将相关类移到了core模块
#include <QtCore/private/qandroidextras_p.h>
#endif
#endif

// 动态申请单个Android权限
bool QtHelper::checkPermission(const QString &permission)
{
#ifdef Q_OS_ANDROID
#if (QT_VERSION >= QT_VERSION_CHECK(5,10,0) && QT_VERSION < QT_VERSION_CHECK(6,0,0))
    // Qt5.10~Qt6.0使用QtAndroid
    QtAndroid::PermissionResult result = QtAndroid::checkPermission(permission);
    if (result == QtAndroid::PermissionResult::Denied) {
        // 权限被拒绝则同步请求
        QtAndroid::requestPermissionsSync(QStringList() << permission);
        result = QtAndroid::checkPermission(permission);
        if (result == QtAndroid::PermissionResult::Denied) {
            return false;
        }
    }
#else
    // Qt6使用QtAndroidPrivate
    QFuture<QtAndroidPrivate::PermissionResult> result = QtAndroidPrivate::requestPermission(permission);
    if (result.resultAt(0) == QtAndroidPrivate::PermissionResult::Denied) {
        return false;
    }
#endif
#endif
    return true;
}

// 一次性申请所有常用Android权限
void QtHelper::initAndroidPermission()
{
    checkPermission("android.permission.CALL_PHONE");
    checkPermission("android.permission.SEND_SMS");
    checkPermission("android.permission.CAMERA");
    checkPermission("android.permission.READ_EXTERNAL_STORAGE");
    checkPermission("android.permission.WRITE_EXTERNAL_STORAGE");

    checkPermission("android.permission.ACCESS_COARSE_LOCATION");
    checkPermission("android.permission.INTERNET");
    checkPermission("android.permission.BLUETOOTH");
    checkPermission("android.permission.BLUETOOTH_SCAN");
    checkPermission("android.permission.BLUETOOTH_CONNECT");
    checkPermission("android.permission.BLUETOOTH_ADVERTISE");
}

// ============================================================================
// 初始化相关
// ============================================================================

// 一次性初始化所有设置
void QtHelper::initAll(bool utf8, bool style, bool tabCenter, int fontSize)
{
    QtHelper::initAndroidPermission();    // 初始化Android权限
    QtHelper::initRand();                 // 初始化随机数种子
    QtHelper::setCode(utf8);              // 设置编码
    QtHelper::setFont(fontSize);          // 设置字体

    if (style) {
        QtHelper::setStyle();             // 设置样式风格
    }

    // 选项卡居中显示
    if (tabCenter) {
        qApp->setStyleSheet("QTabWidget::tab-bar{alignment:center;}");
    }

    // 加载翻译文件
    QtHelper::setTranslator(":/qm/widgets.qm");
    QtHelper::setTranslator(":/qm/qt_zh_CN.qm");
    QtHelper::setTranslator(":/qm/designer_zh_CN.qm");

    // 不使用系统代理配置
    QNetworkProxyFactory::setUseSystemConfiguration(false);
    // 设置当前工作目录为程序所在目录
    QDir::setCurrent(QtHelper::appPath());
    // Qt4需要主动设置程序名称
#if (QT_VERSION < QT_VERSION_CHECK(5,0,0))
    qApp->setApplicationName(QtHelper::appName());
#endif
}

// Qt6 WebEngine头文件
#if (QT_VERSION >= QT_VERSION_CHECK(6,0,0))
#ifdef webengine
#include "qquickwindow.h"
#endif
#endif

// 初始化main函数最早执行的代码
// desktopSettingsAware: 是否应用操作系统字体等设置
// use96Dpi: 是否使用96DPI(禁用高分屏缩放)
// logCritical: 是否打印Qt内部警告信息
void QtHelper::initMain(bool desktopSettingsAware, bool use96Dpi, bool logCritical)
{
#ifdef Q_OS_LINUX
#ifndef Q_OS_ANDROID
    // Qt6默认使用wayland,无边框窗体需要xcb平台
    //qputenv("QT_QPA_PLATFORM", "xcb");
#endif
#endif

#ifdef webengine
    // 禁用WebEngine沙箱和安全策略(允许跨域请求)
    qputenv("QTWEBENGINE_DISABLE_SANDBOX", "1");
    qputenv("QTWEBENGINE_CHROMIUM_FLAGS", "--disable-web-security");
#endif

#if (QT_VERSION >= QT_VERSION_CHECK(5,0,0))
    // 是否应用操作系统设置(如系统字体)
    QApplication::setDesktopSettingsAware(desktopSettingsAware);
#endif

    // 安卓必须启用高分屏
#ifdef Q_OS_ANDROID
    use96Dpi = false;
#endif

    QtHelper::useRatio = use96Dpi;
#if (QT_VERSION >= QT_VERSION_CHECK(5,6,0) && QT_VERSION < QT_VERSION_CHECK(6,0,0))
    // Qt5.6~Qt6.0启用高分屏缩放支持
    if (!use96Dpi) {
        QApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
        QApplication::setAttribute(Qt::AA_UseHighDpiPixmaps);
    }
#endif

#ifdef Q_OS_WIN
    if (use96Dpi) {
        // 强制指定DPI为96(禁用缩放)
        qputenv("QT_FONT_DPI", "96");
#if (QT_VERSION >= QT_VERSION_CHECK(5,0,0))
        QApplication::setAttribute(Qt::AA_Use96Dpi);
#endif
    }
#endif

#if (QT_VERSION >= QT_VERSION_CHECK(5,14,0))
    // 高分屏缩放策略: PassThrough表示不进行整数舍入
    QApplication::setHighDpiScaleFactorRoundingPolicy(Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);
#endif

#if (QT_VERSION >= QT_VERSION_CHECK(5,0,0))
    // 禁用Qt内部警告信息输出
    if (!logCritical) {
        QLoggingCategory::setFilterRules("*.critical=false\n*.warning=false");
    }
#endif

#if (QT_VERSION >= QT_VERSION_CHECK(5,4,0))
    // 设置OpenGL共享上下文(多窗口共享GL资源)
    QApplication::setAttribute(Qt::AA_ShareOpenGLContexts);
#endif

#if (QT_VERSION >= QT_VERSION_CHECK(6,0,0))
#ifdef webengine
    // 修复Qt6中OpenGLWidget与WebEngine共存时的黑屏问题
    QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
#endif
#endif
}

// 初始化OpenGL类型
// type: 1=桌面OpenGL, 2=OpenGLES, 3=软件渲染
void QtHelper::initOpenGL(quint8 type, bool checkCardEnable, bool checkVirtualSystem)
{
#if (QT_VERSION >= QT_VERSION_CHECK(5,4,0))
    // 根据type设置对应的OpenGL后端
    if (type == 1) {
        QApplication::setAttribute(Qt::AA_UseDesktopOpenGL);
    } else if (type == 2) {
        // OpenGLES禁用硬件加速(如ffmpeg的dxva2)
        QApplication::setAttribute(Qt::AA_UseOpenGLES);
    } else if (type == 3) {
        QApplication::setAttribute(Qt::AA_UseSoftwareOpenGL);
    }

    // 显卡被禁用时降级为OpenGLES
    if (checkCardEnable && !isVideoCardEnable()) {
        QApplication::setAttribute(Qt::AA_UseOpenGLES);
    }

    // 虚拟机环境降级为OpenGLES
    if (checkVirtualSystem && isVirtualSystem()) {
        QApplication::setAttribute(Qt::AA_UseOpenGLES);
    }
#endif
}

// ============================================================================
// QSS样式表
// ============================================================================

// 读取qss文件内容
QString QtHelper::getStyle(const QString &qssFile)
{
    QString qss;
    QFile file(qssFile);
    if (file.open(QFile::ReadOnly)) {
#if 0
        qss = QLatin1String(file.readAll());
#else
        // 逐行读取,不依赖文件编码
        // ⚠ 名字是"逐行"，实际是逐 **token**：`stream >> line` 以空白分隔，
        //   于是 "border:1px solid #3d3d4d;" 变成三行，交给 Qt 后 parseDeclaration
        //   在 "solid" 上报错、parseStyleRule 直接 skipTo('}')，**整条规则剩下的声明全废**。
        //   这是本文件最坑的一条，也是 blacksoft.css 必须把尺寸类声明写成单 token
        //   （padding-top/left/... 分开）并排在规则最前面的原因（README 注意事项）。
        //   刻意不修 reader：修好会一次性点亮全仓几百条已死声明，等于给所有页面换肤。
        //   代码里 setStyleSheet() 的内联 QSS 不经本函数，多 token 值正常。
        QStringList list;
        QTextStream stream(&file);
        while (!stream.atEnd()) {
            QString line;
            stream >> line;
            list << line;
        }
        qss = list.join("\n");
#endif
    }

    return qss.trimmed();
}

// 将qss文件设置为全局样式
void QtHelper::setStyle(const QString &qssFile)
{
    QString qss = QtHelper::getStyle(qssFile);
    if (!qss.isEmpty()) {
        // 硬编码约定：QSS 首行必须以 "QPalette{background:#RRGGBB" 开头
        // （如 blacksoft.css 的 "QPalette{background:#444444;}"），
        // 下标 20 恰好是 '#' 的位置，mid(20, 7) 即取出 7 字符颜色值，
        // 用于同步全局调色板底色（影响原生绘制的背景）。改 QSS 时不可动首行格式。
        QString paletteColor = qss.mid(20, 7);
        qApp->setPalette(QPalette(QColor(paletteColor)));
        qApp->setStyleSheet(qss);
    }
}

// ============================================================================
// 命令行/系统检测
// ============================================================================

// 执行外部命令并返回标准输出(去除换行符)
QString QtHelper::doCmd(const QString &program, const QStringList &arguments, int timeout)
{
    QString result;
#ifndef Q_OS_WASM
    QProcess p;
    p.start(program, arguments);
    p.waitForFinished(timeout);
    result = QString::fromLocal8Bit(p.readAllStandardOutput());
    // 清理换行符和多余空格
    result.replace("\r", "");
    result.replace("\n", "");
    result = result.simplified();
    result = result.trimmed();
#endif
    return result;
}

// 检测显卡是否被禁用(通过wmic命令查询)
bool QtHelper::isVideoCardEnable()
{
    QString result;
    bool videoCardEnable = true;

#if defined(Q_OS_WIN)
    QStringList args;
    // 查询显卡名称和状态
    args << "path" << "win32_VideoController" << "get" << "name,Status";
    result = doCmd("wmic", args);
#endif

    // 状态包含Error说明显卡被禁用
    if (result.contains("Error")) {
        videoCardEnable = false;
    }

    return videoCardEnable;
}

// 检测是否运行在虚拟机环境中
bool QtHelper::isVirtualSystem()
{
    QString result;
    bool virtualSystem = false;

#if defined(Q_OS_WIN)
    QStringList args;
    // 查询计算机型号
    args << "computersystem" << "get" << "Model";
    result = doCmd("wmic", args);
#elif defined(Q_OS_LINUX)
    QStringList args;
    // Linux使用lscpu命令
    result = doCmd("lscpu", args);
#endif

    // 检查是否包含虚拟机标识
    if (result.contains("VMware") || result.contains("VirtualBox") || result.contains("Alibaba")) {
        virtualSystem = true;
    }

    return virtualSystem;
}

// ============================================================================
// 消息日志
// ============================================================================

// 是否替换消息中的回车换行符
bool QtHelper::replaceCRLF = true;

// 消息类型编号: 0=发送, 1=接收, 2=解析, 3=错误, 4=提示
QVector<int> QtHelper::msgTypes = QVector<int>() << 0 << 1 << 2 << 3 << 4;

// 消息类型名称(中文)
QVector<QString> QtHelper::msgKeys = QVector<QString>() << QString::fromUtf8("发送") << QString::fromUtf8("接收") << QString::fromUtf8("解析") << QString::fromUtf8("错误") << QString::fromUtf8("提示");

// 消息类型对应颜色(绿色/红色/紫色/橙色/青色)
QVector<QColor> QtHelper::msgColors = QVector<QColor>() << QColor("#3BA372") << QColor("#EE6668") << QColor("#9861B4") << QColor("#FA8359") << QColor("#22A3A9");

// 向文本框追加带时间戳和颜色的消息
// clear: 清空文本框并重置计数
// pause: 暂停追加(返回空字符串)
QString QtHelper::appendMsg(QTextEdit *textEdit, int type, const QString &data, int maxCount, int &currentCount, bool clear, bool pause)
{
    if (clear) {
        textEdit->clear();
        currentCount = 0;
        return QString();
    }

    if (pause) {
        return QString();
    }

    // 超过最大条数时清空重置
    if (currentCount >= maxCount) {
        textEdit->clear();
        currentCount = 0;
    }

    // 根据消息类型设置不同颜色
    QString strType;
    int index = msgTypes.indexOf(type);
    if (index >= 0) {
        strType = msgKeys.at(index);
        textEdit->setTextColor(msgColors.at(index));
    }

    // 可选:过滤回车换行符
    QString strData = data;
    if (replaceCRLF) {
        strData.replace("\r", "");
        strData.replace("\n", "");
    }

    // 拼接时间戳和消息内容
    strData = QString("时间[%1] %2: %3").arg(TIMEMS).arg(strType).arg(strData);
    textEdit->append(strData);
    currentCount++;
    return strData;
}

// ============================================================================
// 无边框窗体
// ============================================================================

// 设置窗体为无边框模式
void QtHelper::setFramelessForm(QWidget *widgetMain, bool tool, bool top, bool menu)
{
    // 设置自定义属性(用于qss样式选择器)
    widgetMain->setProperty("form", true);
    widgetMain->setProperty("canMove", true);

#ifdef __arm__
    // ARM平台需要额外绕过窗口管理器
    widgetMain->setWindowFlags(Qt::FramelessWindowHint | Qt::X11BypassWindowManagerHint);
#else
    widgetMain->setWindowFlags(Qt::FramelessWindowHint);
#endif
    if (tool) {
        // 工具窗口(不在任务栏显示)
        widgetMain->setWindowFlags(widgetMain->windowFlags() | Qt::Tool);
    }
    if (top) {
        // 置顶显示
        widgetMain->setWindowFlags(widgetMain->windowFlags() | Qt::WindowStaysOnTopHint);
    }
    if (menu) {
        // 显示系统菜单和最小化/最大化按钮(仅Windows)
#ifdef Q_OS_WIN
        widgetMain->setWindowFlags(widgetMain->windowFlags() | Qt::WindowSystemMenuHint | Qt::WindowMinMaxButtonsHint);
#endif
    }
}

// ============================================================================
// 消息对话框
// ============================================================================

// 通用消息框(type: 0=信息, 1=错误, 2=询问)
int QtHelper::showMessageBox(const QString &text, int type, int closeSec, bool exec)
{
    int result = 0;
    if (type == 0) {
        showMessageBoxInfo(text, closeSec, exec);
    } else if (type == 1) {
        showMessageBoxError(text, closeSec, exec);
    } else if (type == 2) {
        result = showMessageBoxQuestion(text);
    }

    return result;
}

namespace {

// 文案里是否已经有中日韩文字：有则视为"调用方自己写过的"，不做覆盖
bool containsCjk(const QString &text)
{
    for (const QChar &ch : text) {
        const ushort u = ch.unicode();
        if (u >= 0x3000) {
            return true;
        }
    }
    return false;
}

// 非原生文件对话框的按钮汉化兜底（装了 qt_zh_CN.qm 后 Qt 自己会译成"打开/保存/取消"，
// 这里只照顾词典没覆盖到的情况）
void localizeFileDialogLabels(QFileDialog *dialog)
{
    if (!containsCjk(dialog->labelText(QFileDialog::Accept))) {
        dialog->setLabelText(QFileDialog::Accept,
                             dialog->acceptMode() == QFileDialog::AcceptOpen
                                 ? QStringLiteral("选择")
                                 : QStringLiteral("保存"));
    }
    if (!containsCjk(dialog->labelText(QFileDialog::Reject))) {
        dialog->setLabelText(QFileDialog::Reject, QStringLiteral("取消"));
    }
}

// 全局事件过滤器：标准对话框显示前统一把英文默认文案改成中文。
// 静态版 QMessageBox::information / QFileDialog::getOpenFileName 这类调用点
// 没法逐个包一层，靠这里兜底。
class DefaultTextFilter : public QObject
{
public:
    using QObject::QObject;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() != QEvent::Show) {
            return false;
        }
        if (QMessageBox *box = qobject_cast<QMessageBox *>(watched)) {
            QtHelper::localizeMessageBoxButtons(box);
        } else if (QDialogButtonBox *box = qobject_cast<QDialogButtonBox *>(watched)) {
            // 子控件也会各自收到 Show 事件，所以手写 QDialogButtonBox 的对话框
            // （不是 QMessageBox/QFileDialog 的子树）也能被这一支兜到。
            QtHelper::localizeButtonBox(box);
        } else if (QFileDialog *dialog = qobject_cast<QFileDialog *>(watched)) {
            localizeFileDialogLabels(dialog);
        }
        return false;
    }
};

} // namespace

// 统一消息框标准按钮为中文（原因与实测数据见头文件那条注释：QPlatformTheme 上下文
// 在自带 .qm 里一条都没译，两类标准框都必须显式改写）
void QtHelper::localizeMessageBoxButtons(QMessageBox *box)
{
    if (!box) {
        return;
    }

    const QList<QAbstractButton *> buttons = box->buttons();
    for (QAbstractButton *button : buttons) {
        // 调用方已经自己写了中文（或任意非英文）文案就别动，只兜底 Qt 的英文默认值
        if (containsCjk(button->text())) {
            continue;
        }

        QString text;
        switch (box->standardButton(button)) {
        case QMessageBox::Ok:      text = QStringLiteral("确定"); break;
        case QMessageBox::Cancel:  text = QStringLiteral("取消"); break;
        case QMessageBox::Yes:     text = QStringLiteral("是"); break;
        case QMessageBox::No:      text = QStringLiteral("否"); break;
        case QMessageBox::YesAll:  text = QStringLiteral("全部是"); break;
        case QMessageBox::NoAll:   text = QStringLiteral("全部否"); break;
        case QMessageBox::Close:   text = QStringLiteral("关闭"); break;
        case QMessageBox::Save:    text = QStringLiteral("保存"); break;
        case QMessageBox::Discard: text = QStringLiteral("丢弃"); break;
        case QMessageBox::Apply:   text = QStringLiteral("应用"); break;
        case QMessageBox::Reset:   text = QStringLiteral("重置"); break;
        case QMessageBox::Help:    text = QStringLiteral("帮助"); break;
        default: break;   // NoButton / ActionRole 自定义按钮：文案由调用方定
        }
        if (!text.isEmpty()) {
            button->setText(text);
        }
    }
}

// QDialogButtonBox 的默认文案汉化。
// ⚠ 不能按 ButtonRole 猜文案：实测 `QDialogButtonBox(Save|Discard|Help)` 里 Qt 把 **Save 归到
//   AcceptRole**（只有 Discard 落在 DestructiveRole），按角色映射会把"保存"改成"确定"。
//   所以这里按 Qt 给的那份英文原文查表——那份文案来自 QPlatformTheme，是固定的那几个词。
//   排位不用管：实测 Qt 按角色重排，`addButton(Cancel)` 先加也是"确定在左、取消在右"。
void QtHelper::localizeButtonBox(QDialogButtonBox *box)
{
    if (!box) {
        return;
    }
    static const struct { const char *from; const char *to; } kMap[] = {
        {"OK", "确定"}, {"Cancel", "取消"}, {"Close", "关闭"}, {"Save", "保存"},
        {"Discard", "丢弃"}, {"Apply", "应用"}, {"Reset", "重置"}, {"Restore", "恢复默认"},
        {"Help", "帮助"}, {"Yes", "是"}, {"No", "否"}, {"Retry", "重试"},
        {"Ignore", "忽略"}, {"Abort", "中止"},
    };
    for (QAbstractButton *button : box->buttons()) {
        if (containsCjk(button->text())) {   // 调用方自己写过文案就别覆盖
            continue;
        }
        // Qt 的标准按钮文案带助记符（"&OK"），去掉 & 再比
        QString key = button->text();
        key.remove(QLatin1Char('&'));
        key = key.trimmed();
        for (const auto &entry : kMap) {
            if (key.compare(QLatin1String(entry.from), Qt::CaseInsensitive) == 0) {
                button->setText(QString::fromUtf8(entry.to));
                break;
            }
        }
        // 表里没有的（NoRole / ActionRole 的自定义英文）不动：那本来就是调用方写的，
        // 猜一个中文反而把意图改掉。
    }
}

// 询问框：只给"确定/取消"，返回 Ok 表示用户确认
QMessageBox::StandardButton QtHelper::askConfirm(QWidget *parent, const QString &title,
                                                 const QString &text, bool defaultCancel)
{
    TouchConfirmDialog dlg(parent, title, text, defaultCancel);
    return dlg.exec() == QDialog::Accepted ? QMessageBox::Ok : QMessageBox::Cancel;
}

// 挂全局过滤器，进程生命周期一次
void QtHelper::installMessageBoxTextFilter()
{
    static bool installed = false;
    if (installed) {
        return;
    }
    installed = true;
    qApp->installEventFilter(new DefaultTextFilter(qApp));
}

// 显示信息提示框
void QtHelper::showMessageBoxInfo(const QString &text, int closeSec, bool exec)
{
    QMessageBox box(QMessageBox::Information, "提示", text);
    box.setStandardButtons(QMessageBox::Yes);
    box.button(QMessageBox::Yes)->setText("确定");
    box.exec();
}

// 显示错误提示框
void QtHelper::showMessageBoxError(const QString &text, int closeSec, bool exec)
{
    QMessageBox box(QMessageBox::Critical, "错误", text);
    box.setStandardButtons(QMessageBox::Yes);
    box.button(QMessageBox::Yes)->setText("确定");
    box.exec();
}

// 显示询问框(是/否),返回按钮编号
int QtHelper::showMessageBoxQuestion(const QString &text)
{
    QMessageBox box(QMessageBox::Question, "询问", text);
    box.setStandardButtons(QMessageBox::Yes | QMessageBox::No);
    box.button(QMessageBox::Yes)->setText("确定");
    box.button(QMessageBox::No)->setText("取消");
    return box.exec();
}

// ============================================================================
// 文件对话框
// ============================================================================

// 初始化文件对话框(汉化标签、设置目录、调整尺寸)
void QtHelper::initDialog(QFileDialog *dialog, const QString &title, const QString &acceptName,
                          const QString &dirName, bool native, int width, int height)
{
    dialog->setWindowTitle(title);
    // 汉化对话框标签文本
    dialog->setLabelText(QFileDialog::Accept, acceptName);
    dialog->setLabelText(QFileDialog::Reject, "取消(&C)");
    dialog->setLabelText(QFileDialog::LookIn, "查看");
    dialog->setLabelText(QFileDialog::FileName, "名称");
    dialog->setLabelText(QFileDialog::FileType, "类型");

    // 设置默认显示目录
    if (!dirName.isEmpty()) {
        dialog->setDirectory(dirName);
    }

    // 设置对话框尺寸
    if (width > 0 && height > 0) {
#ifdef Q_OS_ANDROID
        // 安卓根据横竖屏自适应尺寸
        bool horizontal = (QtHelper::deskWidth() > QtHelper::deskHeight());
        if (horizontal) {
            width = QtHelper::deskWidth() / 2;
            height = QtHelper::deskHeight() - 50;
        } else {
            width = QtHelper::deskWidth() - 10;
            height = QtHelper::deskHeight() / 2;
        }
#endif
        dialog->setFixedSize(width, height);
    }

    // 是否使用本地系统对话框
    dialog->setOption(QFileDialog::DontUseNativeDialog, !native);
}

// 获取对话框结果,自动补全扩展名
QString QtHelper::getDialogResult(QFileDialog *dialog)
{
    QString result;
    if (dialog->exec() == QFileDialog::Accepted) {
        result = dialog->selectedFiles().first();
        if (!result.contains(".")) {
            // 从文件类型过滤器中提取扩展名
            QString filter = dialog->selectedNameFilter();
            if (filter.contains("*.")) {
                filter = filter.split("(").last();
                filter = filter.mid(0, filter.length() - 1);
                // 取第一个扩展名(排除*.*)
                if (!filter.contains("*.*")) {
                    filter = filter.split(" ").first();
                    result = result + filter.mid(1, filter.length());
                }
            }
        }
    }
    return result;
}

// 打开文件对话框
QString QtHelper::getOpenFileName(const QString &filter, const QString &dirName, const QString &fileName,
                                  bool native, int width, int height)
{
    QFileDialog dialog;
    initDialog(&dialog, "打开文件", "选择(&S)", dirName, native, width, height);

    if (!filter.isEmpty()) {
        dialog.setNameFilter(filter);
    }

    // 设置默认选中的文件名
    dialog.selectFile(fileName);
    return getDialogResult(&dialog);
}

// 保存文件对话框
QString QtHelper::getSaveFileName(const QString &filter, const QString &dirName, const QString &fileName,
                                  bool native, int width, int height)
{
    QFileDialog dialog;
    initDialog(&dialog, "保存文件", "保存(&S)", dirName, native, width, height);

    if (!filter.isEmpty()) {
        dialog.setNameFilter(filter);
    }

    dialog.selectFile(fileName);
    // 设置模态类型(允许输入文件名)
    dialog.setWindowModality(Qt::WindowModal);
    // 置顶显示
    dialog.setWindowFlags(dialog.windowFlags() | Qt::WindowStaysOnTopHint);
    return getDialogResult(&dialog);
}

// 选择目录对话框
QString QtHelper::getExistingDirectory(const QString &dirName, bool native, int width, int height)
{
    QFileDialog dialog;
    initDialog(&dialog, "选择目录", "选择(&S)", dirName, native, width, height);
    dialog.setOption(QFileDialog::ReadOnly);
    // 仅显示目录
    dialog.setFileMode(QFileDialog::Directory);
    dialog.setOption(QFileDialog::ShowDirsOnly);
    return getDialogResult(&dialog);
}

// ============================================================================
// 加密/校验
// ============================================================================

// 异或加密/解密(单字符密钥,对称操作)
// 加密和解密使用相同的操作
QString QtHelper::getXorEncryptDecrypt(const QString &value, char key)
{
    // 密钥范围校正
    if (key < 0 || key >= 127) {
        key = 127;
    }

    // Qt5.9+输出的加密字符串前会加@String前缀,需要去掉
    QString result = value;
    if (result.startsWith("@String")) {
        result = result.mid(8, result.length() - 9);
    }

    // 逐字符与密钥异或
    for (int i = 0; i < result.length(); ++i) {
        result[i] = QChar(result.at(i).toLatin1() ^ key);
    }
    return result;
}

// 异或校验(所有字节异或得到一个字节)
quint8 QtHelper::getOrCode(const QByteArray &data)
{
    int len = data.length();
    quint8 result = 0;
    for (int i = 0; i < len; ++i) {
        result ^= data.at(i);
    }

    return result;
}

// 校验码(所有字节求和,取模256)
quint8 QtHelper::getCheckCode(const QByteArray &data)
{
    int len = data.length();
    quint8 temp = 0;
    for (int i = 0; i < len; ++i) {
        temp += data.at(i);
    }

    return temp % 256;
}

// ============================================================================
// 表格初始化
// ============================================================================

// 初始化QTableView公共属性
void QtHelper::initTableView(QTableView *tableView, int rowHeight, bool headVisible, bool edit, bool stretchLast)
{
    // 设置自定义属性(用于qss样式选择器)
    tableView->setProperty("model", true);
    tableView->setWordWrap(false);                         // 禁用自动换行
    tableView->setTextElideMode(Qt::ElideNone);            // 超长文本不显示省略号
    tableView->setAlternatingRowColors(false);              // 不交替行颜色
    tableView->verticalHeader()->setVisible(headVisible);  // 垂直表头可见性
    tableView->horizontalHeader()->setHighlightSections(false); // 表头选中不高亮
    tableView->horizontalHeader()->setStretchLastSection(stretchLast); // 最后一列拉伸
    tableView->horizontalHeader()->setMinimumSectionSize(0);  // 最小列宽
    tableView->horizontalHeader()->setFixedHeight(rowHeight); // 表头高度
    tableView->verticalHeader()->setDefaultSectionSize(rowHeight); // 默认行高
    tableView->setSelectionBehavior(QAbstractItemView::SelectRows);    // 选中整行
    tableView->setSelectionMode(QAbstractItemView::SingleSelection);   // 单选模式

    // 表头不可点击排序
#if (QT_VERSION >= QT_VERSION_CHECK(5,0,0))
    tableView->horizontalHeader()->setSectionsClickable(false);
#else
    tableView->horizontalHeader()->setClickable(false);
#endif

    // 编辑模式设置
    if (edit) {
        // 单击或双击进入编辑
        tableView->setEditTriggers(QAbstractItemView::CurrentChanged | QAbstractItemView::DoubleClicked);
    } else {
        // 禁止编辑
        tableView->setEditTriggers(QAbstractItemView::NoEditTriggers);
    }
}

// 打开文件并弹出确认框
void QtHelper::openFile(const QString &fileName, const QString &msg)
{
#ifdef __arm__
    return;
#endif
    if (!QFile(fileName).exists()) {
        return;
    }
    // 确认后用系统默认程序打开
    if (QtHelper::showMessageBoxQuestion(msg + "成功，确定现在就打开吗？") == QMessageBox::Yes) {
        QString url = QString("file:///%1").arg(fileName);
        QDesktopServices::openUrl(QUrl(url, QUrl::TolerantMode));
    }
}

// 检查ini配置文件是否完整
// 返回false表示需要重新生成配置文件
bool QtHelper::checkIniFile(const QString &iniFile)
{
    QFile file(iniFile);
    // 文件大小为0说明配置丢失
    if (file.size() == 0) {
        return false;
    }

    // 逐行检查每个key是否有value
    if (file.open(QFile::ReadOnly)) {
        bool ok = true;
        while (!file.atEnd()) {
            QString line = file.readLine();
            line.replace("\r", "");
            line.replace("\n", "");
            QStringList list = line.split("=");

            if (list.count() == 2) {
                QString key = list.at(0);
                QString value = list.at(1);
                // value为空说明配置不完整
                if (value.isEmpty()) {
                    qDebug() << TIMEMS << "ini node no value" << key;
                    ok = false;
                    break;
                }
            }
        }

        if (!ok) {
            return false;
        }
    } else {
        return false;
    }

    return true;
}

// 首尾截断字符串显示(用于文件名过长时的省略)
// left: 保留左侧字符数, right: 保留右侧字符数
// file: 是否去掉扩展名, mid: 省略号字符
QString QtHelper::cutString(const QString &text, int len, int left, int right, bool file, const QString &mid)
{
    QString result = text;
    // 文件名模式:先去掉扩展名
    if (file && result.contains(".")) {
        int index = result.lastIndexOf(".");
        result = result.mid(0, index);
    }

    // 超过长度时截断为: 前缀...后缀
    if (result.length() > len) {
        result = QString("%1%2%3").arg(result.left(left)).arg(mid).arg(result.right(right));
    }

    return result;
}

// ============================================================================
// 图片缩放/居中
// ============================================================================

// 根据图片尺寸和窗体区域计算居中缩放后的区域
// scaleMode: 0=自动调整(仅当图片大于容器时缩放), 1=等比缩放, 2=拉伸填充
QRect QtHelper::getCenterRect(const QSize &imageSize, const QRect &widgetRect, int borderWidth, int scaleMode)
{
    QSize newSize = imageSize;
    // 减去边框宽度得到有效区域
    QSize widgetSize = widgetRect.size() - QSize(borderWidth * 1, borderWidth * 1);

    if (scaleMode == 0) {
        // 仅当图片超出容器时才缩放
        if (newSize.width() > widgetSize.width() || newSize.height() > widgetSize.height()) {
            newSize.scale(widgetSize, Qt::KeepAspectRatio);
        }
    } else if (scaleMode == 1) {
        // 始终等比缩放
        newSize.scale(widgetSize, Qt::KeepAspectRatio);
    } else {
        // 拉伸填充(忽略宽高比)
        newSize = widgetSize;
    }

    // 计算居中坐标
    int x = widgetRect.center().x() - newSize.width() / 2;
    int y = widgetRect.center().y() - newSize.height() / 2;
    // 偏移1像素避免偶数坐标导致的渲染问题
    x += (x % 2 == 0 ? 1 : 0);
    y += (y % 2 == 0 ? 1 : 0);
    return QRect(x, y, newSize.width(), newSize.height());
}

// 缩放图片到指定尺寸
// fast: true=快速缩放(性能好), false=平滑缩放(质量高)
void QtHelper::getScaledImage(QImage &image, const QSize &widgetSize, int scaleMode, bool fast)
{
    Qt::TransformationMode mode = fast ? Qt::FastTransformation : Qt::SmoothTransformation;
    if (scaleMode == 0) {
        // 仅当图片超出容器时才缩放
        if (image.width() > widgetSize.width() || image.height() > widgetSize.height()) {
            image = image.scaled(widgetSize, Qt::KeepAspectRatio, mode);
        }
    } else if (scaleMode == 1) {
        // 始终等比缩放
        image = image.scaled(widgetSize, Qt::KeepAspectRatio, mode);
    } else {
        // 拉伸填充
        image = image.scaled(widgetSize, Qt::IgnoreAspectRatio, mode);
    }
}

// ============================================================================
// 时间/大小格式化
// ============================================================================

// 毫秒数转MM:SS格式字符串
QString QtHelper::getTimeString(qint64 time)
{
    time = time / 1000;
    // 分钟和秒数都补零到2位
    QString min = QString("%1").arg(time / 60, 2, 10, QChar('0'));
    QString sec = QString("%2").arg(time % 60, 2, 10, QChar('0'));
    return QString("%1:%2").arg(min).arg(sec);
}

// QElapsedTimer转秒数字符串(保留3位小数)
QString QtHelper::getTimeString(QElapsedTimer timer)
{
    return QString::number((float)timer.elapsed() / 1000, 'f', 3);
}

// 文件大小转可读字符串(KB/MB/GB/TB)
QString QtHelper::getSizeString(quint64 size)
{
    float num = size;
    QStringList list;
    list << "KB" << "MB" << "GB" << "TB";

    QString unit("bytes");
    QStringListIterator i(list);
    // 循环除以1024直到小于1024
    while (num >= 1024.0 && i.hasNext()) {
        unit = i.next();
        num /= 1024.0;
    }

    return QString("%1 %2").arg(QString::number(num, 'f', 2)).arg(unit);
}

// ============================================================================
// 系统设置
// ============================================================================

// 设置系统日期时间
// Windows通过cmd命令设置,Linux通过date命令和hwclock同步硬件时钟
void QtHelper::setSystemDateTime(const QString &year, const QString &month, const QString &day, const QString &hour, const QString &min, const QString &sec)
{
#ifdef Q_OS_WIN
    QProcess p;
    // 先设置日期(date YYYY-MM-DD)
    p.start("cmd", QStringList());
    p.waitForStarted();
    p.write(QString("date %1-%2-%3\n").arg(year).arg(month).arg(day).toLatin1());
    p.closeWriteChannel();
    p.waitForFinished(1000);
    p.close();
    // 再设置时间(time HH:MM:SS.00)
    p.start("cmd", QStringList());
    p.waitForStarted();
    p.write(QString("time %1:%2:%3.00\n").arg(hour).arg(min).arg(sec).toLatin1());
    p.closeWriteChannel();
    p.waitForFinished(1000);
    p.close();
#else
    // Linux: date命令格式 MMDDHHmmYYYY.ss
    QString cmd = QString("date %1%2%3%4%5.%6").arg(month).arg(day).arg(hour).arg(min).arg(year).arg(sec);
    system(cmd.toLatin1());
    // 同步到硬件时钟
    system("hwclock -w");
#endif
}

// 设置开机自启动(当前程序)
void QtHelper::runWithSystem(bool autoRun)
{
    QtHelper::runWithSystem(qApp->applicationName(), qApp->applicationFilePath(), autoRun);
}

// 设置开机自启动(指定程序)
// 通过Windows注册表Run键实现
void QtHelper::runWithSystem(const QString &fileName, const QString &filePath, bool autoRun)
{
#ifdef Q_OS_WIN
    // 写入注册表Run键(autoRun=false时清空路径值)
    QSettings reg("HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run", QSettings::NativeFormat);
    reg.setValue(fileName, autoRun ? QDir::toNativeSeparators(filePath) : "");
#endif
}

// 启动外部程序(已在运行则不重复启动)
void QtHelper::start(const QString &path, const QString &name, bool bin)
{
#ifdef Q_OS_WIN
    QString cmd1 = "tasklist";
    QString cmd2 = QString("%1/%2%3").arg(path).arg(name).arg(bin ? ".exe" : "");
#else
    QString cmd1 = "ps -aux";
    QString cmd2 = QString("%1/%2").arg(path).arg(name);
#endif

#ifndef Q_OS_WASM
    // 先检查进程是否已运行
    QProcess p;
    p.start(cmd1, QStringList());
    if (p.waitForFinished()) {
        QString result = p.readAll();
        if (result.contains(name)) {
            return; // 已在运行,跳过
        }
    }

    // 路径含空格时加引号(兼容Program Files等路径)
    if (cmd2.contains(" ")) {
        cmd2 = "\"" + cmd2 + "\"";
    }

    // 切换到程序所在目录后启动
    QDir::setCurrent(path);
    QProcess::startDetached(cmd2, QStringList());
    // 启动完成后切回默认目录
    QDir::setCurrent(QtHelper::appPath());
#endif
}
