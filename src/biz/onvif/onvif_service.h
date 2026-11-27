#pragma once

#include "onvif_types.h"

#include <QByteArray>
#include <QHash>
#include <QHostAddress>
#include <QObject>
#include <QQueue>
#include <QString>

#include <functional>

class QUdpSocket;
class QNetworkAccessManager;
class QTimer;

// Runs in a worker QThread: WS-Discovery, ONVIF device service and media
// service queries. Emits incremental results so the scan dialog can list
// devices while they are still being queried.
class OnvifService : public QObject {
    Q_OBJECT
public:
    explicit OnvifService(QObject* parent = nullptr);
    ~OnvifService() override;

    void setCredentials(const QString& username, const QString& password);
    void setScanTimeout(int milliseconds);

public slots:
    void start();
    void shutdown();
    void startScan();
    void stopScan();
    void addManualHost(const QString& host);

signals:
    void deviceFound(OnvifDevice device);
    void deviceUpdated(OnvifDevice device);
    void scanState(const QString& message, bool running);
    void scanFinished();
    void logMessage(const QString& message);

private:
    using ReplyHandler = std::function<void(int httpStatus, const QByteArray& body)>;

    void ensureInitialized();
    void sendProbe(const QHostAddress& address, quint16 port);
    QByteArray buildProbe() const;
    void onReadyRead();
    void handleProbeMatches(const QByteArray& data, const QHostAddress& sender);

    void enqueueEnrichment(const QString& uuid);
    void processEnrichment();
    void fetchTime();
    void fetchDeviceInfo();
    void fetchProfiles();
    void fetchStreamUri();
    void finishEnrichment(int status, const QString& error = {});

    void requestSoap(const QString& url, const QByteArray& body, const QString& action,
                     ReplyHandler handler);
    QByteArray securityHeader() const;
    QByteArray soapEnvelope(const QString& body, bool withAuth) const;
    QString serviceUrl(const OnvifDevice& device) const;

    QString username_;
    QString password_;
    int scanTimeoutMs_ = 6000;
    int timeOffsetSec_ = 0;

    QUdpSocket* socket_ = nullptr;
    QNetworkAccessManager* nam_ = nullptr;
    QTimer* probeTimer_ = nullptr;
    QTimer* finishTimer_ = nullptr;
    int probesLeft_ = 0;
    bool scanning_ = false;

    QHash<QString, OnvifDevice> devices_;
    QQueue<QString> enrichQueue_;
    QString currentUuid_;
    bool enriching_ = false;
    int stage_ = 0;
    int profileIndex_ = 0;
    int resolvedProfiles_ = 0;
};
