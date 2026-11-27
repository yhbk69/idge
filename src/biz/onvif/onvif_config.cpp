#include "onvif_config.h"

#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>

bool OnvifConfig::load(const QString &path, OnvifConfig *out, QString *error) {
    if (!out) return false;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("cannot open config file: %1").arg(path);
        return false;
    }
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        if (error) *error = QStringLiteral("invalid config json: %1").arg(parseError.errorString());
        return false;
    }
    const QJsonObject onvif = document.object().value(QStringLiteral("onvif")).toObject();
    if (onvif.isEmpty()) {
        if (error) *error = QStringLiteral("no onvif section");
        return false;
    }
    out->username = onvif.value(QStringLiteral("username")).toString();
    out->password = onvif.value(QStringLiteral("password")).toString();
    const int timeout = onvif.value(QStringLiteral("scanTimeoutMs")).toInt(out->scanTimeoutMs);
    out->scanTimeoutMs = qBound(1000, timeout, 30000);
    const int maxSelect = onvif.value(QStringLiteral("maxSelect")).toInt(out->maxSelect);
    out->maxSelect = qBound(1, maxSelect, 4);
    return true;
}
