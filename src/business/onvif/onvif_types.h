#pragma once

#include <QMetaType>
#include <QString>
#include <QVector>

// One selectable media profile (channel/stream) of an ONVIF device.
struct OnvifProfile {
    QString token;
    QString name;
    QString encoding;
    int width = 0;
    int height = 0;
    int fps = 0;
    QString rtspUrl;
};

struct OnvifDevice {
    enum Status {
        Discovered = 0,
        Enriching = 1,
        Ready = 2,
        NeedsAuth = 3,
        Failed = 4
    };

    QString uuid;
    QString xaddr;
    QString host;
    int port = 80;
    QString manufacturer;
    QString model;
    QString firmware;
    QString serial;
    QString scopes;
    QVector<OnvifProfile> profiles;
    int status = Discovered;
    QString error;

    QString displayName() const {
        if (!model.isEmpty() && !host.isEmpty()) return QStringLiteral("%1 (%2)").arg(model, host);
        if (!host.isEmpty()) return host;
        return uuid;
    }
};

// Resolved camera selected by the user; slot identity is assigned by the caller.
struct SelectedCamera {
    QString uuid;
    QString host;
    QString name;
    QString profileToken;
    QString rtspUrl;
    int width = 0;
    int height = 0;
    int fps = 0;
};

Q_DECLARE_METATYPE(OnvifDevice)
Q_DECLARE_METATYPE(OnvifProfile)
Q_DECLARE_METATYPE(SelectedCamera)
Q_DECLARE_METATYPE(QVector<SelectedCamera>)
