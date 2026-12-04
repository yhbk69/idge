#ifndef IDGE_ONVIF_CONFIG_H
#define IDGE_ONVIF_CONFIG_H

#include <QString>

/// config.json 的 onvif 段；缺省值与 caichao 分支一致
struct OnvifConfig {
    QString username;
    QString password;
    int scanTimeoutMs = 6000;
    int maxSelect = 4;

    static bool load(const QString &path, OnvifConfig *out, QString *error = nullptr);
};

#endif
