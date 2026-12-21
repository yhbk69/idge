// ============================================================================
// theme.cpp - 设计令牌构造器 + 运行期亮/暗主题（令牌定义见 theme.h）
// ============================================================================

#include "theme.h"
#include <QString>
#include <QComboBox>
#include <QDir>
#include <QEvent>
#include <QHash>
#include <QRegularExpression>
#include <QColor>
#include <QSettings>
#include <QtMath>
#include <QStyledItemDelegate>

namespace
{

// 只改高度，其余全部交给 QStyledItemDelegate（字体、对齐、图标位置都不动）。
class TouchItemDelegate : public QStyledItemDelegate
{
public:
    TouchItemDelegate(int rowH, QObject *parent)
        : QStyledItemDelegate(parent), rowH_(rowH) {}

    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        QSize s = QStyledItemDelegate::sizeHint(option, index);
        s.setHeight(qMax(s.height(), rowH_));
        return s;
    }

private:
    int rowH_;
};

// 下拉不吃滚轮。滚动区里一次"想翻页"的滚轮手势会落在下拉上，当场改掉当前项并触发
// activated —— 而 activated 的槽是"写配置 + 落盘"，于是配置被一次无意的滚动改了
// （2026-10-31 板上实测：把某模型的「跟随全局」滚成了 0.15 并写进了 config.json）。
class WheelGuard : public QObject
{
public:
    explicit WheelGuard(QObject *parent) : QObject(parent) {}

protected:
    bool eventFilter(QObject *, QEvent *e) override
    {
        if (e->type() == QEvent::Wheel) {
            e->ignore();
            return true;
        }
        return false;
    }
};

// 一个角色 = 暗色值 + 亮色值 + 中性 token。
// theme.h 里的常量都是 dark 值，所有内联 QSS 历史上也都用 dark 值生成；
// 归一化时先把两套主题里出现的色值统一换成 token，再按当前主题渲染回去。
// 这条路径是幂等的：同一份样式表重复归一化不会继续变色。
struct ColorRole
{
    const char *dark;
    const char *light;
    const char *token;
};

const ColorRole kColors[] = {
    {"#0B0E12", "#F1F4F8", "bg"},
    {"#1A2028", "#FFFFFE", "panel"},
    {"#151A21", "#ECF0F5", "field"},
    {"#6F7A89", "#94A3B8", "border"},
    {"#222932", "#F7F9FC", "alt"},
    {"#2B333E", "#DBEAFE", "hover"},
    {"#9FC6FF", "#155EEF", "accent"},
    {"#F2F5F9", "#0F172A", "text"},
    {"#96A1B1", "#475569", "muted"},
    {"#FF6B6B", "#B42318", "danger"},
    {"#63D6A6", "#087443", "success"},
    {"#FFB86B", "#9A4A00", "warning"},
    {"#7DB2FF", "#1565C0", "info"},
    {"#0B3B70", "#1E6FD9", "btn2"},
    {"#1E5FA8", "#4A9BFF", "btn2hover"},
    {"#BFD9FF", "#138FA8", "sky"},
    {"#7FA8E8", "#0B6E8A", "skypress"},
    {"#C42B34", "#9B1C1C", "dangerpress"},
    {"#8FE0BC", "#35A96A", "successhover"},
    {"#14324A", "#BFE6F5", "selected"},
    {"#060910", "#C8D6E5", "pressbg"},
    {"#04060B", "#B6C6D8", "pressbg2"},
    {"#262C36", "#C7D2DF", "inddisabled"},
    {"#3A424E", "#B8C4D2", "inddisabledborder"},
    {"#5C6675", "#9AA8B8", "inddisabledfill"},
    {"#8A94A3", "#6B7A8C", "disabledtext"},
    {"#FFB4AB", "#B3261E", "exittext"},
    {"#FFDAD6", "#8E1B16", "exithover"},
    {"#4A1518", "#FDE8E6", "exitbg"},
    {"#612124", "#F9DEDA", "exitbgpress"},
    {"#C5DAFF", "#6FC7E8", "accenthover"},
    {"#00315F", "#FBFDFF", "onsolid"},
};

QString preferenceFile()
{
    QDir dir(QDir::currentPath());
    if (!dir.exists(QStringLiteral("data")))
        dir.mkpath(QStringLiteral("data"));
    return dir.filePath(QStringLiteral("data/ui_theme.ini"));
}

struct ThemeState
{
    theme::Mode mode = theme::Mode::Light;
};

ThemeState &state()
{
    static ThemeState s = []() {
        ThemeState st;
        QSettings settings(preferenceFile(), QSettings::IniFormat);
        const QString v = settings.value(QStringLiteral("mode"), QStringLiteral("light"))
                              .toString();
        st.mode = v.compare(QStringLiteral("dark"), Qt::CaseInsensitive) == 0
                      ? theme::Mode::Dark
                      : theme::Mode::Light;
        return st;
    }();
    return s;
}

struct Matcher
{
    QRegularExpression re;
    QHash<QString, QString> hexToToken;
};

Matcher buildMatcher()
{
    Matcher m;
    QStringList alternatives;
    for (const ColorRole &r : kColors) {
        const QString dark = QString::fromLatin1(r.dark).toLower();
        const QString light = QString::fromLatin1(r.light).toLower();
        m.hexToToken.insert(dark, QString::fromLatin1(r.token));
        m.hexToToken.insert(light, QString::fromLatin1(r.token));
        alternatives << QRegularExpression::escape(dark)
                     << QRegularExpression::escape(light);
    }
    // 所有色值都是 #RRGGBB，长度相同，不需要按长度排序。
    m.re = QRegularExpression(alternatives.join(QLatin1Char('|')),
                              QRegularExpression::CaseInsensitiveOption);
    return m;
}

}  // namespace

namespace theme
{

Mode mode()
{
    return state().mode;
}

bool isLight()
{
    return state().mode == Mode::Light;
}

void setMode(Mode m)
{
    state().mode = m;
    QSettings settings(preferenceFile(), QSettings::IniFormat);
    settings.setValue(QStringLiteral("mode"),
                      m == Mode::Dark ? QStringLiteral("dark") : QStringLiteral("light"));
    settings.sync();
}

const char *color(const char *darkColor)
{
    if (!darkColor || state().mode == Mode::Dark)
        return darkColor;
    const QString key = QString::fromLatin1(darkColor).toLower();
    for (const ColorRole &r : kColors) {
        if (QString::fromLatin1(r.dark).toLower() == key)
            return r.light;
    }
    return darkColor;   // 不在主题表里的字面色（如 #dc3232）保持原样
}

const char *onColor(const char *darkColor)
{
    if (!darkColor)
        return TEXT;
    const QColor c(QString::fromLatin1(darkColor));
    auto lin = [](double v) {
        return v <= 0.03928 ? v / 12.92 : qPow((v + 0.055) / 1.055, 2.4);
    };
    const double luma = 0.2126 * lin(c.redF()) + 0.7152 * lin(c.greenF())
                        + 0.0722 * lin(c.blueF());
    // 0.18 落在中性面（最高 ~0.05）与彩底（最低 ~0.31）之间，判据只看 dark 档 → 主题无关。
    return luma < 0.18 ? TEXT : ONSOLID;
}

QString normalizeStyleSheet(const QString &src)
{
    if (src.isEmpty())
        return src;

    static const Matcher matcher = buildMatcher();
    QStringList parts;
    int last = 0;
    QRegularExpressionMatchIterator it = matcher.re.globalMatch(src);
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        parts << src.mid(last, match.capturedStart() - last);
        parts << QStringLiteral("@@IDGE_THEME_%1@@")
                     .arg(matcher.hexToToken.value(match.captured().toLower()));
        last = match.capturedEnd();
    }
    parts << src.mid(last);
    QString out = parts.join(QString());

    for (const ColorRole &r : kColors) {
        out.replace(QStringLiteral("@@IDGE_THEME_%1@@").arg(QLatin1String(r.token)),
                    QLatin1String(state().mode == Mode::Light ? r.light : r.dark));
    }
    return out;
}

QString adaptStyleSheet(const QString &qss)
{
    return normalizeStyleSheet(qss);
}

QString text(const char *c, int px, bool bold)
{
    return QString("color:%1;font-size:%2px;%3")
        .arg(color(c))
        .arg(px)
        .arg(bold ? QStringLiteral("font-weight:bold;") : QString());
}

QString chip(const char *fg, const char *bg, int px, int radius)
{
    // 徽标只把 padding 从 2x8 抬到 3x9，**不设 min-height**：
    // chip 常贴在按钮/卡片内部，撑高会把宿主顶变形。
    return QString("color:%1;background:%2;font-size:%3px;border-radius:%4px;padding:3px 9px;")
        .arg(color(fg), color(bg))
        .arg(px)
        .arg(radius);
}

QString field(const char *bg)
{
    // T2：min-height 不含 padding/border → 总高 50 + 2*6 + 2*1 = 64px ≈ 7.2mm。
    // 不写这一句，blacksoft.css 的输入件档位会被每一处内联 field() 打穿。
    return QString("color:%1;background:%2;border:1px solid %3;border-radius:12px;"
                   "min-height:%4px;padding:6px 10px;")
        .arg(color(TEXT), color(bg), color(BORDER))
        .arg(TOUCH_FIELD_MIN_H);
}

QString panel(const char *bg)
{
    // 带选择器 = 只作用于分组框自身；裸声明会漏给子件，见 theme.h 的 panel() 注释。
    // margin-top 必须与皮肤层 .QGroupBox 同值：标题画在 margin 区，留不够就压边框。
    return QString("QGroupBox { color:%1; background:%2; border:1px solid %3; border-radius:12px;"
                   "margin-top:%4px; }")
        .arg(color(TEXT), color(bg), color(BORDER), QString::number(GROUPBOX_TITLE_MARGIN));
}

QString miniButton(const char *bg)
{
    // T3：40 + 2*8 + 2*1 = 58px ≈ 6.5mm（旧版 52px 低于 6mm 手套下限）。
    // 带选择器 = 只作用于按钮自身：内联裸声明会压过应用级 :hover/:pressed，
    // 导致这些按钮在触屏上点按毫无反馈；这里连同两态一起给出。
    // 全部走 color()：运行期切主题后，新构造的按钮也直接拿当前配色。
    return QString(
               "QPushButton,QToolButton{color:%1;background:%2;border-radius:10px;"
               "min-height:%3px;padding:8px 14px;border:1px solid %4;}"
               "QPushButton:hover,QToolButton:hover{border-color:%5;}"
               "QPushButton:pressed,QToolButton:pressed{background:%2;border:2px solid %5;}")
        .arg(color(onColor(bg)), color(bg), QString::number(TOUCH_ROW_MIN_H), color(BORDER), color(ACCENT));
}

QString mainButton(const char *bg)
{
    // T1：64 + 2*8 + 2*1 = 82px ≈ 9.2mm。padding 与 miniButton 同值，只有 min-height 差档，
    // 这样同一批按钮换档时横向留白一致，不会出现"高度变了宽度没变"的错位。
    return QString(
               "QPushButton,QToolButton{color:%1;background:%2;border-radius:10px;"
               "min-height:%3px;padding:8px 14px;border:1px solid %4;}"
               "QPushButton:hover,QToolButton:hover{border-color:%5;}"
               "QPushButton:pressed,QToolButton:pressed{background:%2;border:2px solid %5;}")
        .arg(color(onColor(bg)), color(bg), QString::number(TOUCH_MAIN_MIN_H), color(BORDER), color(ACCENT));
}

void makeComboTouch(QComboBox *combo, int rowH)
{
    if (!combo)
        return;
    combo->setItemDelegate(new TouchItemDelegate(rowH, combo));
    combo->installEventFilter(new WheelGuard(combo));
}

}  // namespace theme
