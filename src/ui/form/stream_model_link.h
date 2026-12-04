#ifndef STREAM_MODEL_LINK_H
#define STREAM_MODEL_LINK_H

#include "ConfigManager.h"

#include <QString>
#include <QStringList>

/**
 * @file stream_model_link.h
 * @brief 视频流 ↔ 模型 的双向展示口径（仅 UI，不参与配置解析）
 *
 * 新口径：模型不再是「挂在通道上」，而是「每个任务绑定一个模型、每条流开启若干任务」；
 * 两个界面需要同一份关系的两个方向：
 *   - 模型管理：某模型被哪些视频流使用（经任务反向推导）；
 *   - 视频流管理：某视频流用了哪些模型（经 features→tasks 正向推导）。
 * 没有 source_id、却配了模型的内联通道用 @chN 作伪流 id，界面显示「通道N（内联）」——
 * 否则这类仍在跑的配置会从两个界面里一起消失。
 *
 * 事实源始终是 ConfigManager，本文件只做只读换算，不写配置、不缓存。
 */
namespace stream_model {

inline QString inlineId(int ch)
{
    return QStringLiteral("@ch%1").arg(ch);
}

inline bool isInlineId(const QString &id)
{
    return id.startsWith(QLatin1Char('@'));
}

inline int inlineChannel(const QString &id)
{
    return id.mid(1).toInt();
}

/// 流的显示名：注册表取备注（空则 id），内联通道取「通道N（内联）」
inline QString label(const ConfigManager &cfg, const QString &id)
{
    if (isInlineId(id))
        return QStringLiteral("通道%1（内联）").arg(inlineChannel(id) + 1);
    const VideoSourceCfg s = cfg.videoSource(id);
    return s.note.isEmpty() ? id : s.note;
}

/// 所有可选流 id：注册表条目 + 有模型的内联通道
inline QStringList allIds(const ConfigManager &cfg)
{
    QStringList ids = cfg.videoSourceIds();
    ids.removeDuplicates();
    for (int ch = 0; ch < cfg.channelCount(); ++ch) {
        if (cfg.channelSourceId(ch).isEmpty() && !cfg.channelModelIds(ch).isEmpty()) {
            const QString id = inlineId(ch);
            if (!ids.contains(id))
                ids << id;
        }
    }
    return ids;
}

/// 某通道归属的流 id：无注册表引用但配了模型时归到内联伪流
inline QString idOfChannel(const ConfigManager &cfg, int ch)
{
    const QString id = cfg.channelSourceId(ch);
    return id.isEmpty() && !cfg.channelModelIds(ch).isEmpty() ? inlineId(ch) : id;
}

/// 流 → 模型：注册表流按 features→tasks 展开，内联流仍用 channels[].models
inline QStringList modelIds(const ConfigManager &cfg, const QString &streamId)
{
    QStringList out;
    if (isInlineId(streamId)) {
        return cfg.channelModelIds(inlineChannel(streamId));
    }
    for (const QString &task : cfg.streamFeatures(streamId)) {
        const QString id = cfg.taskModel(task);
        if (!id.isEmpty() && !out.contains(id))
            out << id;
    }
    return out;
}

/// 模型 → 流：用到该模型的流 id（去重）
inline QStringList streamIds(const ConfigManager &cfg, const QString &libId)
{
    QStringList out;
    for (const QString &id : allIds(cfg))
        if (modelIds(cfg, id).contains(libId))
            out << id;
    return out;
}

/// 至少用了一个模型的流（报警类别设置只需要这些流）
inline QStringList activeIds(const ConfigManager &cfg)
{
    QStringList out;
    for (const QString &id : allIds(cfg))
        if (!modelIds(cfg, id).isEmpty())
            out << id;
    return out;
}

inline QString joinLabels(const ConfigManager &cfg, const QStringList &ids)
{
    QStringList labels;
    for (const QString &id : ids)
        labels << label(cfg, id);
    return labels.isEmpty() ? QStringLiteral("—") : labels.join(QStringLiteral("、"));
}

} // namespace stream_model

#endif // STREAM_MODEL_LINK_H
