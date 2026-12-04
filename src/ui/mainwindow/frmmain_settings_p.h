#ifndef FRMMAIN_SETTINGS_P_H
#define FRMMAIN_SETTINGS_P_H

#include <Qt>

// ── 设置页各页签内容区的可视档位 ─────────────────────────────
// 为什么必须写**最小**高度：每个页签的滚动区都是 QScrollArea(widgetResizable)，
// 内容区只会被撑到"各块最小高度之和"（板端实测：内容 minimumSizeHint=1177 时布局就
// 只给 1177，谁的下限小谁被压扁），没有下限的表格/日志会塌成表头那一截，表现就是
// "模型参数/模型库/运行日志整块折叠、看不见内容"。上限只用来防止模型多了把页面撑得没边。
// ⚠ 这个下限还得躲开 QSS：任何一条命中该控件的 min-height 规则都会在 polish 时**改写**
//   minimumSize（不是取大），代码里设的值会被顶掉 —— 见 theme::panel() 的说明。
// kTableHeaderH 是实测档（16px 字 + ::section 的 4px 上下 padding），差几像素无妨：
// 这里要的是"至少能看清 N 行"，不是像素级对齐。
constexpr int kTableHeaderH = 48;
constexpr int kModelTableMinRows = 5;   ///< 两张模型表至少露 5 行（约 330px）
constexpr int kModelTableMaxRows = 8;   ///< 再多就靠页内滚动，不把别的块顶出屏
constexpr int kLogMinLines = 12;        ///< 运行日志至少 12 行（现场靠它排障）
constexpr int kLogLineH = 24;           ///< 16px 字的行高

// 调试设置页五个子标签的索引——分组归属的唯一事实源：
//   页0 通道与检测：系统信息 / 视频通道 / 检测配置 / 报警配置
//   页1 模型：模型管理 / 模型库
//   页2 报警规则：电子围栏 / 登高守护
//   页3 服务链路：WebSocket / Pad 服务端 / Pad HTTP 面
//   页4 运行日志：运行日志
// 改分组归属时只动这张表 + 各插入点的取值，不动分组框本身。
enum SettingsTab {
    kTabChannelDetect = 0,
    kTabModels = 1,
    kTabAlarmRules = 2,
    kTabServices = 3,
    kTabLog = 4,
    kTabCount = 5
};

// 下拉每一项的两个角色：kind 决定"选中它意味着什么动作"，id 只在 kind=流 时有意义。
// 动作判据存于 Qt::UserRole，显示文本只用于界面呈现。
enum SourcePickKind {
    kPickStream = 0,   ///< 引用注册表里的一条流（id 见 kSrcRoleStreamId）
    kPickInline = 1,   ///< 使用通道内联的 source
    kPickNone = 2,     ///< 不选流：这一路不开
    kPickBroken = 3,   ///< 配置里的 source_id 在注册表里已不存在（悬空引用，只展示不可选动作）
};
static const int kSrcRoleKind = Qt::UserRole;
static const int kSrcRoleStreamId = Qt::UserRole + 1;

// 置信度下拉的两个特殊项（存的是 QComboBox 的 itemData）：
constexpr int kConfFollowGlobal = -1;   ///< 「(跟随全局)」= 删掉 conf_threshold 这个键
constexpr int kConfCustom = -2;         ///< 手改 JSON 得到的非档位值：只显示，不是动作

/// 当前配置解析出的推理任务总数，供设置页各子模块共用。
int configuredTaskCount();

#endif // FRMMAIN_SETTINGS_P_H
