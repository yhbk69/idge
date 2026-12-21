#ifndef THEME_H
#define THEME_H

#include <QString>

class QComboBox;

/**
 * @file theme.h
 * @brief 全站设计令牌（色板 + 字阶 + 常用样式构造器）—— 单一事实源
 *
 * 约定（2026-09-24 UI 统一批次确立；2026-11-27 亮色默认批次补充）：
 *   - 新增代码禁止再手写内联色值/字号，一律引用本文件常量或 text() 构造器；
 *   - 常量的字面值是 **dark 档**颜色，直接拼进 QSS 字符串就等于把控件钉回深色。
 *     必须经 color()/onColor() 或本文件的构造器；`.arg(theme::PANEL)` 是错的写法。
 *   - 令牌与 src/ui/core/qss/blacksoft.css 的注释色板保持一致，改主题两处同步。
 *
 * 用法：
 *   label->setStyleSheet(theme::text(theme::TEXT_MUTED, theme::FS_HINT));
 *   panel->setStyleSheet(QString("background:%1;border:1px solid %2;border-radius:8px;")
 *                            .arg(theme::color(theme::PANEL), theme::color(theme::BORDER)));
 *   btn->setStyleSheet(theme::mainButton(theme::DANGER));   // 彩底前景由 onColor() 定
 */

namespace theme
{

// ========== 运行期主题 ==========
// 默认亮色（工地强光下可读），暗色保留给夜间/弱光。
// theme.h 里所有颜色常量都是 dark 值，作为令牌名使用；helpers 与 QSS 会按当前主题映射。
enum class Mode { Light, Dark };

Mode mode();                    ///< 当前主题（首次调用从 data/ui_theme.ini 读，缺省 Light）
bool isLight();
void setMode(Mode m);           ///< 立即切换并持久化偏好
const char *color(const char *darkColor);  ///< 把一个 dark 令牌映射成当前主题色值

/**
 * @brief 实心色块（彩底按钮/徽标）上该用哪个前景令牌。
 *
 * 判据只看 **dark 档底色的相对亮度**（阈值 0.18）：彩底（DANGER/SUCCESS/ACCENT/
 * WARNING）亮度高 → 返回 ONSOLID；中性面（HOVER/FIELD/PANEL/BG）与深底（BTN_SECONDARY，
 * 2026-12-18 起为 primaryContainer 深海军蓝）→ 返回 TEXT。
 * 用 dark 值判而不是用当前主题值判，是为了让这个决定**与主题无关**：
 * 返回的是令牌本身而非实色，切换主题时 normalizeStyleSheet 才会把它重渲染成新主题的
 * 正确前景；若在这里直接吐实色，切完主题文字就会停在旧主题的取色上。
 */
const char *onColor(const char *darkColor);

/// 把任意一份含主题色值的 QSS 归一化到当前主题。
/// 幂等：dark→token→当前色，重复调用不会继续变色。既用于全局皮肤，也用于内联样式。
QString normalizeStyleSheet(const QString &style);
QString adaptStyleSheet(const QString &qss);   ///< 语义别名，给全局 blacksoft.css 用

// ========== 色板（与 blacksoft.css 主题注释一致；dark 主题值） ==========
// 2026-12-18 Pad app-main 对齐批次：暗色档整体切换到 app-main values-night 的 MD3 灰蓝体系
// （bg #0B0E12 / surface 梯度 / primary #9FC6FF），亮色档同步 outline 柔边框（#94A3B8）
// 与 state_warn（#9A4A00）。用户裁决：边框对比度跟随 app-main，不再保留 11-27 强光提亮档。
// 所有改动必须同步 theme.cpp kColors 表与 blacksoft.css（hex 映射即 token 本身）。
constexpr const char *BG            = "#0B0E12";  ///< 页面背景（MD3 night surface 底）
constexpr const char *PANEL         = "#1A2028";  ///< 面板/卡片底（surfaceContainer）
constexpr const char *FIELD         = "#151A21";  ///< 输入控件底（surfaceLow）
constexpr const char *BORDER        = "#6F7A89";  ///< 边框（outline，亮档对应柔灰蓝 #94A3B8）
constexpr const char *ALT           = "#222932";  ///< 交替行底（surfaceHigh）
constexpr const char *HOVER         = "#2B333E";  ///< 悬停底（surfaceHighest；亮档=primaryContainer #DBEAFE）
constexpr const char *ACCENT        = "#9FC6FF";  ///< 强调色（primary；亮档 #155EEF）
constexpr const char *TEXT          = "#F2F5F9";  ///< 主文字（onSurface）
constexpr const char *TEXT_MUTED    = "#96A1B1";  ///< 次要文字/提示（onSurfaceMuted）
constexpr const char *DANGER        = "#FF6B6B";  ///< 危险/报警（state_danger）
constexpr const char *SUCCESS       = "#63D6A6";  ///< 成功/正常（state_ok）
constexpr const char *WARNING       = "#FFB86B";  ///< 警告（state_warn）
constexpr const char *INFO          = "#7DB2FF";  ///< 已办结（报警「已处置」）：区别于 SUCCESS 的"已确认＝看过"
constexpr const char *BTN_SECONDARY = "#0B3B70";  ///< 次级按钮底（primaryContainer 暗档实底，前景走 TEXT）

// ========== 交互态（hover/pressed，来自点名/盘点批次并全站收敛） ==========
constexpr const char *BTN_SECONDARY_HOVER = "#1E5FA8";  ///< 次级按钮悬停
constexpr const char *SKY                 = "#BFD9FF";  ///< 亮蓝按钮悬停
constexpr const char *SKY_PRESSED         = "#7FA8E8";  ///< 亮蓝按钮按下
constexpr const char *DANGER_PRESSED      = "#C42B34";  ///< 危险按钮按下
constexpr const char *SUCCESS_HOVER       = "#8FE0BC";  ///< 成功按钮悬停（亮）

// ========== 字阶（px，ARM 上 QtHelper 不再强制放大） ==========
// 2026-11-26 全局可读性批次：基础正文 20→24，其余字阶同档上调；
// 与 main.cpp::QtHelper::setFont(24) 和 blacksoft.css 全局 24px 保持一致。
constexpr int FS_BADGE = 20;  ///< 角标
constexpr int FS_HINT  = 21;  ///< 提示文字
constexpr int FS_NAV   = 22;  ///< 顶部/左侧导航按钮标题
constexpr int FS_BODY  = 24;  ///< 正文基础
constexpr int FS_CARD  = 26;  ///< 卡片/分组标题
constexpr int FS_PAGE  = 34;  ///< 页面标题
constexpr int FS_KPI   = 40;  ///< KPI 大数字

// ========== 彩底前景（实心色块上的文字） ==========
// 不是某一套主题的实色，而是"压在彩底上的前景"这一角色：暗色档给深墨（亮彩底配深字），
// 亮色档给近白（深彩底配白字）。取值刻意不与色板里任何一档重码，否则 token 化会歧义。
constexpr const char *ONSOLID = "#00315F";  ///< 彩底前景（dark 档 #00315F / light 档 #FBFDFF）

// ========== 触屏命中区档（2026-10-29 触屏批次） ==========
// 目标硬件实测：DSI-1 1920x1200、goodix-ts 十寸面板、≈226PPI（1mm ≈ 8.9 逻辑 px），
// 且工程未启用 HiDPI 缩放 → 这里的数字就是毫米换算的直接输入。
// Qt QSS 的 min-height 不含 padding 与 border：总高 = min-height + 2*padding_v + 2*border。
// 本轮（2026-11-23 小屏放大批次）：字号与命中区**同步放大**（字阶 +4、标题 +6），
// 保持字号/命中区比例，既防截字又进一步易点击。纯图标钮（TOUCH_ICON_BTN）不随字号走。
// 2026-11-27 手套档：上一版 T3 只有 52px ≈ 5.8mm，低于 6mm 手套下限。
// 本轮把 T1/T2/T3/表格行整档抬升，字号不动——只长命中区，避免截字。
constexpr int TOUCH_MAIN_MIN_H  = 64;  ///< T1 主操作/导航：64 + 2*8 + 2*1 = 82px ≈ 9.2mm
constexpr int TOUCH_FIELD_MIN_H = 50;  ///< T2 输入件：50 + 2*6 + 2*1 = 64px ≈ 7.2mm
constexpr int TOUCH_ROW_MIN_H   = 40;  ///< T3 表格内次级钮：40 + 2*8 + 2*1 = 58px ≈ 6.5mm
constexpr int TOUCH_ICON_BTN    = 64;  ///< T4 纯图标钮边长：64px ≈ 7.2mm（标题栏宽度受限，不再放大）
constexpr int TOUCH_TABLE_ROW   = 80;  ///< 表格行高：80px ≈ 9.0mm（与 T3 同档留 22px 余量）
constexpr int TOUCH_PRIMARY_MIN_H = 88; ///< T0 一级动作：88 + 2*8 + 2*1 = 106px ≈ 11.9mm，仅用于卡片/确认框主钮
// TOUCH_FIELD_H 是 T2 的**总高**，给代码里 setMinimumHeight 用（皮肤对 QCheckBox 没有高度档，
// indicator 就是全部命中区，只能自己抬）。与 TOUCH_TABLE_ROW 是两个独立口径：
// 一个是"输入件要多高"，一个是"表格一行要多高"，改任意一个都不该连带另一个。
constexpr int TOUCH_FIELD_H     = 64;  ///< T2 总高（setMinimumHeight 直接可用）
constexpr int TOUCH_MAIN_H      = 82;  ///< T1 总高（弹窗关闭钮这类代码里定尺寸的场合）

// ========== 顶部导航字号（去 icon 后单独调大的一档） ==========
// 导航钮从"图上字下"变"只有字"，横向不再被 22px 图标占位，才敢抬到比正文更大。
// 只给导航行用，别处不要引用。
constexpr int FS_NAV_TOUCH = 26;

/// QGroupBox 标题区高度：普通标题 26px 粗体行高约 34px，
/// 但 checkable 分组框的 ::indicator 已放大到 52px，标题行高由它决定。
/// margin-top 取 56px ≈ 52px 指示器 + 4px 呼吸，blacksoft.css 同值。
constexpr int GROUPBOX_TITLE_MARGIN = 56;

// ========== 常用样式构造器 ==========

/**
 * @brief 文字样式：颜色 + 字号（可选加粗）
 * 形如 "color:#96A1B1;font-size:21px;font-weight:bold;"
 */
QString text(const char *color, int px, bool bold = false);

/**
 * @brief 文字 + 背景 + 圆角胶囊（徽标/小按钮常用）
 */
QString chip(const char *fg, const char *bg, int px, int radius = 4);

/**
 * @brief 输入框微样式：主文字 + 指定底色 + 标准边框圆角（默认 FIELD 底）
 */
QString field(const char *bg = FIELD);

/**
 * @brief 分组框容器的底：与 field() 同配色，但**只描自己、不带 min-height/padding**。
 *
 * ⚠ 容器一律用它，不要用 field()：field() 是裸声明（无选择器），Qt 会把它顺着父子链
 *   漏给组里的每一个子件。而 QSS 的 min-height 是**赋值**不是"与现有下限取大"
 *   （QStyleSheetStyle::setGeometry 只在规则声明了 min-height 时才写 minimumSize），
 *   于是漏到 QTableWidget 上就把代码里的 setMinimumHeight(328) 改成 56，整组被压到
 *   65px、两行表单叠成一行。2026-11-02 板端实测：设置页三张带 field() 的分组框全部
 *   塌成 65px，同一页没带 field() 的 WebSocket 分组框高度正常（193px=自身 sizeHint）。
 */
QString panel(const char *bg = PANEL);

/**
 * @brief 内联小按钮微样式（清空/浏览等）：主文字 + 指定底色
 */
QString miniButton(const char *bg);

/**
 * @brief 页级主操作钮（T1）：与 miniButton 同配色，只是命中区从 48 抬到 72。
 *
 * 判据只有一条：**这个按钮不在表格行里**。表格行高 56，行内钮必须走 T3 才不被行边界裁掉；
 * 而页面上独立的一级动作（保存/连接/导入/删除选中）用 T3 实测只有 5.4mm，低于 6mm 下限。
 * 2026-11-01 板端实测把这两档混用的代价照了出来：设置页 10 处页级钮全是 88x48。
 */
QString mainButton(const char *bg);

/**
 * @brief 把 QComboBox **弹出列表**的行高抬到触屏档（默认 T5 表格行 56px）。
 *
 * ⚠ 为什么不是 QSS：`QComboBox QAbstractItemView::item { min-height }` 写在 combo 自己的
 *   样式表里、还是写在 `combo->view()` 的样式表里，**都不生效**（2026-10-31 用独立探针程序
 *   实测：两种写法弹层行高都停在字体算出的 40px，只有换 item delegate 才变成 56px）。
 *   弹层行高由 QComboBoxListView::sizeHintForRow 决定，它只认 delegate 给的尺寸。
 *   后果是真实的：20 项 × 32px 的下拉在十寸屏上既按不准、首项还会被顶到屏幕外。
 *
 * 顺带把**滚轮**吃掉：下拉在滚动区里被滚一下就会改当前项并触发 activated，
 * 而 activated 的槽是"写配置 + 落盘"，等于一次无意的手势改了配置。
 */
void makeComboTouch(QComboBox *combo, int rowH = TOUCH_TABLE_ROW);

}  // namespace theme

#endif  // THEME_H
