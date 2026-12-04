#include "onvif_config.h"

#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>

bool OnvifConfig::load(const QString &path, OnvifConfig *out, QString *error) {
    if (!out) return false;
    // 老 runtime config 里没有 onvif 段是正常态：不能因此禁用搜索按钮。
    // 缺文件/缺段/解析失败都退回缺省值，让 WS-Discovery 先匿名扫描；
    // 需要认证的设备会在结果里显示"需要认证"，此时再让用户补配置。
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("no onvif config at %1, using defaults").arg(path);
        return true;
    }
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        if (error) *error = QStringLiteral("invalid config json (%1), using ONVIF defaults").arg(parseError.errorString());
        return true;
    }
    const QJsonObject onvif = document.object().value(QStringLiteral("onvif")).toObject();
    if (onvif.isEmpty()) {
        if (error) *error = QStringLiteral("no onvif section, using defaults");
        return true;
    }
    out->username = onvif.value(QStringLiteral("username")).toString();
    out->password = onvif.value(QStringLiteral("password")).toString();
    const int timeout = onvif.value(QStringLiteral("scanTimeoutMs")).toInt(out->scanTimeoutMs);
    out->scanTimeoutMs = qBound(1000, timeout, 30000);
    const int maxSelect = onvif.value(QStringLiteral("maxSelect")).toInt(out->maxSelect);
    out->maxSelect = qBound(1, maxSelect, 4);
    return true;
}
