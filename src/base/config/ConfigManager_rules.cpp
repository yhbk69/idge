/**
 * @file ConfigManager_rules.cpp
 * @brief 电子围栏与守护规则配置。
 */

#include "ConfigManager.h"
#include "runtime_paths.h"
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QHash>
#include <QDebug>
#include <QDir>
#include <QDateTime>
#include <QTextStream>

#include <algorithm>
#include <cerrno>
#include <cstdio>    // ::rename（配置原子替换，审计 P1-9）
#include <cstring>   // strerror
// 摄像头节点实探测（V4L2）
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/videodev2.h>
#include "ConfigManager_p.h"

bool ConfigManager::geofenceEnabled() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return root_["geofence"].toObject()["enabled"].toBool(false);
}

// geofence 段里是否显式写了 enabled 键。缺段/缺键都算"没有显式决定"，
// FenceManager 的有形状兜底启用只对这种情况生效（审计 P2-3）。
bool ConfigManager::geofenceEnabledExplicit() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return root_["geofence"].toObject().contains("enabled");
}

/**
 * @brief 设置电子围栏启用状态
 * @param enabled: true=启用围栏检测，false=禁用
 */
void ConfigManager::setGeofenceEnabled(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject gf = root_["geofence"].toObject();
    gf["enabled"] = enabled;
    root_["geofence"] = gf;
}

/**
 * @brief 读退役键 geofence.mode（只读，供老形状迁移补角色）
 * @return: "inside_alarm"（默认）或 "outside_alarm"
 *
 * 运行期已无判断读它 —— 报警规则现在是每个围栏形状自带的 role。
 * 唯一的消费者是 FenceManager::loadFromConfig()：给 role 缺失的老形状补角色
 * （outside_alarm → workzone，其余 → forbidden）。该键仅存在于 V1 配置。
 */
QString ConfigManager::geofenceMode() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return root_["geofence"].toObject()["mode"].toString("inside_alarm");
}

/**
 * @brief 获取所有通道的围栏配置
 * @return: QJsonObject，key 为通道号字符串（"0","1","2","3"），value 为该通道的围栏形状列表
 */
QJsonObject ConfigManager::geofenceChannels() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return root_["geofence"].toObject()["channels"].toObject();
}

/**
 * @brief 设置所有通道的围栏配置
 * @param channels: QJsonObject，key 为通道号字符串，value 为围栏形状列表
 */
void ConfigManager::setGeofenceChannels(const QJsonObject &channels)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject gf = root_["geofence"].toObject();
    gf["channels"] = channels;
    root_["geofence"] = gf;
}

/**
 * @brief 获取围栏触发类别（单值）
 * @return 类别名，缺省/为空时返回 "person"
 *
 * 围栏报警不属于级联模型的任何一个槽位，判定只看"这一路里是不是人"，
 * 所以这里是一个类别名而不是列表。留空回落 "person"：语义只有一种
 * （按这个类别进围栏几何判定），不存在"空列表=不过滤"那种会把
 * helmet/vest 也报成入侵的坑。
 */
QString ConfigManager::geofenceAlarmClass() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const QString cls =
        root_["geofence"].toObject()["alarmClass"].toString().trimmed();
    return cls.isEmpty() ? QStringLiteral("person") : cls;
}

/** @brief 设置围栏触发类别（传空串则回落 "person"） */
void ConfigManager::setGeofenceAlarmClass(const QString &cls)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject gf = root_["geofence"].toObject();
    gf["alarmClass"] = cls.trimmed().isEmpty() ? QStringLiteral("person") : cls.trimmed();
    root_["geofence"] = gf;
}

/**
 * @brief 围栏报警节流窗口（秒），缺省 10
 * @note 缺键与"写了但类型不对"都会得到 10（QJsonValue::toInt(10)）；
 *       本 getter **不夹区间**，负数会被原样透传给 AlarmManager::ingestFenceAlarm——
 *       想关节流请去关 geofence.enabled，别指望写 0 或负数。
 */
int ConfigManager::geofenceThrottleSeconds() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return root_["geofence"].toObject()["throttleSeconds"].toInt(10);
}

/**
 * @brief 写围栏节流窗口
 * @param seconds >0 时原样写入；**<=0 一律写成 10**，不是"存 0 表示不节流"。
 *        想缩短到 1 秒就传 1；传 0 得到的还是 10（与本键的缺省值同一个数，
 *        刻意不给"关掉"这个语义，因为 0 秒节流 = 每帧一条报警，那是事故不是配置）。
 */
void ConfigManager::setGeofenceThrottleSeconds(int seconds)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject gf = root_["geofence"].toObject();
    gf["throttleSeconds"] = seconds > 0 ? seconds : 10;
    root_["geofence"] = gf;
}

// ============================================================================
// 登高守护配置
// ============================================================================
// 与 geofence 同款：不写默认段，getter 兜底（enabled 兜底 true——没挂梯子模型的
// 通道根本不会激活守护，默认关只会重演"围栏默认不触发"那个现场坑）。
// 几何比例阈值（climberDx/Dy、spotterDx/Dy、iouMatch、lostSeconds）没有独立
// getter：解码线程拿 ladderguardConfig() 整段快照自己兜底，少九把锁。
// ============================================================================
QJsonObject ConfigManager::ladderguardConfig() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return root_["ladderguard"].toObject();
}

bool ConfigManager::ladderguardEnabled() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return root_["ladderguard"].toObject()["enabled"].toBool(true);
}

void ConfigManager::setLadderguardEnabled(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject lg = root_["ladderguard"].toObject();
    lg["enabled"] = enabled;
    root_["ladderguard"] = lg;
}

double ConfigManager::ladderguardGraceSeconds() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return root_["ladderguard"].toObject()["graceSeconds"].toDouble(2.0);
}

void ConfigManager::setLadderguardGraceSeconds(double seconds)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject lg = root_["ladderguard"].toObject();
    lg["graceSeconds"] = seconds > 0 ? seconds : 2.0;
    root_["ladderguard"] = lg;
}

double ConfigManager::ladderguardClearSeconds() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return root_["ladderguard"].toObject()["clearSeconds"].toDouble(1.0);
}

void ConfigManager::setLadderguardClearSeconds(double seconds)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject lg = root_["ladderguard"].toObject();
    lg["clearSeconds"] = seconds > 0 ? seconds : 1.0;
    root_["ladderguard"] = lg;
}

// ============================================================================
// 动火监护配置
// ============================================================================
// 与 ladderguard 同款：不写默认段，getter 兜底（enabled 兜底 true——没挂明火模型
// 的通道根本不会激活，默认关只会重演"功能默认不触发"那个现场坑）。
// ============================================================================
QJsonObject ConfigManager::fireguardConfig() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return root_["fireguard"].toObject();
}

bool ConfigManager::fireguardEnabled() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return root_["fireguard"].toObject()["enabled"].toBool(true);
}

void ConfigManager::setFireguardEnabled(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject fg = root_["fireguard"].toObject();
    fg["enabled"] = enabled;
    root_["fireguard"] = fg;
}

int ConfigManager::fireguardMinPersons() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const int n = root_["fireguard"].toObject()["minPersons"].toInt(2);
    return n >= 1 ? n : 2;
}

void ConfigManager::setFireguardMinPersons(int persons)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject fg = root_["fireguard"].toObject();
    fg["minPersons"] = persons >= 1 ? persons : 2;
    root_["fireguard"] = fg;
}

double ConfigManager::fireguardGraceSeconds() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return root_["fireguard"].toObject()["graceSeconds"].toDouble(2.0);
}

void ConfigManager::setFireguardGraceSeconds(double seconds)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject fg = root_["fireguard"].toObject();
    fg["graceSeconds"] = seconds > 0 ? seconds : 2.0;
    root_["fireguard"] = fg;
}

double ConfigManager::fireguardClearSeconds() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return root_["fireguard"].toObject()["clearSeconds"].toDouble(1.0);
}

void ConfigManager::setFireguardClearSeconds(double seconds)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject fg = root_["fireguard"].toObject();
    fg["clearSeconds"] = seconds > 0 ? seconds : 1.0;
    root_["fireguard"] = fg;
}

// ============================================================================
// 数据库配置
// ============================================================================
// config.json 中的 database 段格式：
// {
//   "database": {
//     "storeDetections": true,        // 是否将报警相关的检测数据存入 detections 表
//     "detectionRetentionDays": 30    // 检测数据保留天数（超过自动清理）
//   }
// }
// ============================================================================

/**
 * @brief 是否启用检测数据存储
 * @return: true=将报警相关的检测数据存入 detections 表，false=只存 alarms 表
 */
