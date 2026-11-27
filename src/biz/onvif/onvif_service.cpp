#include "onvif_service.h"

#include <QCryptographicHash>
#include <QDate>
#include <QDateTime>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRandomGenerator>
#include <QSslError>
#include <QStringList>
#include <QTime>
#include <QTimer>
#include <QUdpSocket>
#include <QUrl>
#include <QUuid>
#include <QXmlStreamReader>

#include <cstring>
#include <vector>

namespace {

struct XmlNode {
    QString name;
    QString text;
    std::vector<XmlNode> children;
    QHash<QString, QString> attrs;
};

XmlNode parseNode(QXmlStreamReader& reader) {
    XmlNode node;
    node.name = reader.name().toString();
    for (const auto& attribute : reader.attributes())
        node.attrs.insert(attribute.name().toString(), attribute.value().toString());
    while (!reader.atEnd()) {
        reader.readNext();
        if (reader.isStartElement()) {
            node.children.push_back(parseNode(reader));
        } else if (reader.isCharacters()) {
            if (!reader.isWhitespace()) node.text += reader.text().toString();
        } else if (reader.isEndElement()) {
            break;
        }
    }
    return node;
}

XmlNode parseXml(const QByteArray& data) {
    QXmlStreamReader reader(data);
    XmlNode document;
    document.name = QStringLiteral("document");
    while (!reader.atEnd()) {
        reader.readNext();
        if (reader.isStartElement()) {
            document.children.push_back(parseNode(reader));
            break;
        }
    }
    return document;
}

const XmlNode* child(const XmlNode& node, const char* name) {
    const QString wanted = QString::fromLatin1(name);
    for (const auto& candidate : node.children)
        if (candidate.name == wanted) return &candidate;
    return nullptr;
}

QVector<const XmlNode*> childElements(const XmlNode& node, const char* name) {
    QVector<const XmlNode*> result;
    const QString wanted = QString::fromLatin1(name);
    for (const auto& candidate : node.children)
        if (candidate.name == wanted) result.append(&candidate);
    return result;
}

const XmlNode* path(const XmlNode& node, std::initializer_list<const char*> names) {
    const XmlNode* current = &node;
    for (const char* name : names) {
        current = child(*current, name);
        if (!current) return nullptr;
    }
    return current;
}

QString textAt(const XmlNode& node, std::initializer_list<const char*> names) {
    const XmlNode* found = path(node, names);
    return found ? found->text.trimmed() : QString{};
}

int intAt(const XmlNode& node, std::initializer_list<const char*> names) {
    bool ok = false;
    const int value = textAt(node, names).toInt(&ok);
    return ok ? value : 0;
}

QString xmlEscape(QString value) {
    return value.replace(QLatin1Char('&'), QStringLiteral("&amp;"))
        .replace(QLatin1Char('<'), QStringLiteral("&lt;"))
        .replace(QLatin1Char('>'), QStringLiteral("&gt;"))
        .replace(QLatin1Char('"'), QStringLiteral("&quot;"));
}

QString normalizeHost(QString host) {
    host = host.trimmed();
    if (host.isEmpty()) return {};
    if (host.contains(QStringLiteral("://"))) {
        const QUrl url(host);
        host = url.host();
    }
    const int slash = host.indexOf(QLatin1Char('/'));
    if (slash > 0) host = host.left(slash);
    return host;
}

} // namespace

OnvifService::OnvifService(QObject* parent) : QObject(parent) {
    qRegisterMetaType<OnvifDevice>("OnvifDevice");
    qRegisterMetaType<OnvifProfile>("OnvifProfile");
    qRegisterMetaType<SelectedCamera>("SelectedCamera");
}

OnvifService::~OnvifService() { shutdown(); }

void OnvifService::setCredentials(const QString& username, const QString& password) {
    username_ = username;
    password_ = password;
}

void OnvifService::setScanTimeout(int milliseconds) {
    scanTimeoutMs_ = qBound(1000, milliseconds, 30000);
}

void OnvifService::start() { ensureInitialized(); }

void OnvifService::shutdown() {
    if (probeTimer_) probeTimer_->stop();
    if (finishTimer_) finishTimer_->stop();
    scanning_ = false;
    enriching_ = false;
    enrichQueue_.clear();
    currentUuid_.clear();
    devices_.clear();
    delete socket_;
    socket_ = nullptr;
    delete nam_;
    nam_ = nullptr;
}

void OnvifService::ensureInitialized() {
    if (socket_ && nam_) return;
    if (!socket_) {
        socket_ = new QUdpSocket(this);
        socket_->bind(QHostAddress(QHostAddress::AnyIPv4), 0);
        connect(socket_, &QUdpSocket::readyRead, this, &OnvifService::onReadyRead);
    }
    if (!nam_) nam_ = new QNetworkAccessManager(this);
    if (!probeTimer_) {
        probeTimer_ = new QTimer(this);
        probeTimer_->setInterval(900);
        connect(probeTimer_, &QTimer::timeout, this, [this]() {
            sendProbe(QHostAddress(QStringLiteral("239.255.255.250")), 3702);
            if (--probesLeft_ <= 0) probeTimer_->stop();
        });
    }
    if (!finishTimer_) {
        finishTimer_ = new QTimer(this);
        finishTimer_->setSingleShot(true);
        connect(finishTimer_, &QTimer::timeout, this, [this]() {
            scanning_ = false;
            if (probeTimer_) probeTimer_->stop();
            emit scanState(QStringLiteral("搜索完成，共发现 %1 台设备").arg(devices_.size()), false);
            emit scanFinished();
        });
    }
}

QByteArray OnvifService::buildProbe() const {
    const QString messageId = QStringLiteral("uuid:%1")
        .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    return QStringLiteral(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<e:Envelope xmlns:e=\"http://www.w3.org/2003/05/soap-envelope\" "
        "xmlns:w=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\" "
        "xmlns:d=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\" "
        "xmlns:dn=\"http://www.onvif.org/ver10/network/wsdl\">"
        "<e:Header><w:MessageID>%1</w:MessageID>"
        "<w:To e:mustUnderstand=\"true\">urn:schemas-xmlsoap-org:ws:2005:04:discovery</w:To>"
        "<w:Action e:mustUnderstand=\"true\">http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe</w:Action>"
        "</e:Header><e:Body><d:Probe><d:Types>dn:NetworkVideoTransmitter</d:Types></d:Probe></e:Body>"
        "</e:Envelope>").arg(messageId).toUtf8();
}

void OnvifService::sendProbe(const QHostAddress& address, quint16 port) {
    if (!socket_) return;
    socket_->writeDatagram(buildProbe(), address, port);
}

void OnvifService::startScan() {
    ensureInitialized();
    devices_.clear();
    enrichQueue_.clear();
    enriching_ = false;
    currentUuid_.clear();
    scanning_ = true;
    emit scanState(QStringLiteral("正在搜索网络中的 ONVIF 设备…"), true);
    sendProbe(QHostAddress(QStringLiteral("239.255.255.250")), 3702);
    probesLeft_ = 2;
    probeTimer_->start();
    finishTimer_->start(scanTimeoutMs_);
}

void OnvifService::stopScan() {
    if (probeTimer_) probeTimer_->stop();
    if (finishTimer_) finishTimer_->stop();
    scanning_ = false;
    emit scanState(QStringLiteral("搜索已停止"), false);
    emit scanFinished();
}

void OnvifService::addManualHost(const QString& host) {
    ensureInitialized();
    const QString ip = normalizeHost(host);
    if (ip.isEmpty()) return;
    const QString uuid = QStringLiteral("manual:%1").arg(ip);
    if (devices_.contains(uuid)) return;
    OnvifDevice device;
    device.uuid = uuid;
    device.host = ip;
    device.port = 80;
    device.xaddr = QStringLiteral("http://%1/onvif/device_service").arg(ip);
    device.status = OnvifDevice::Discovered;
    devices_.insert(uuid, device);
    emit deviceFound(device);
    emit scanState(QStringLiteral("正在查询手动添加的设备 %1…").arg(ip), scanning_);
    QHostAddress address(ip);
    if (!address.isNull()) sendProbe(address, 3702);
    enqueueEnrichment(uuid);
}

void OnvifService::onReadyRead() {
    if (!socket_) return;
    while (socket_->hasPendingDatagrams()) {
        QByteArray datagram;
        datagram.resize(static_cast<int>(socket_->pendingDatagramSize()));
        QHostAddress sender;
        quint16 senderPort = 0;
        socket_->readDatagram(datagram.data(), datagram.size(), &sender, &senderPort);
        handleProbeMatches(datagram, sender);
    }
}

void OnvifService::handleProbeMatches(const QByteArray& data, const QHostAddress& sender) {
    const XmlNode root = parseXml(data);
    const XmlNode* matches = path(root, {"Envelope", "Body", "ProbeMatches"});
    if (!matches) return;
    for (const XmlNode* match : childElements(*matches, "ProbeMatch")) {
        QString uuid = textAt(*match, {"EndpointReference", "Address"});
        const QString xaddrs = textAt(*match, {"XAddrs"});
        const QString scopes = textAt(*match, {"Scopes"});
        const QStringList urls = xaddrs.split(QLatin1Char(' '), QString::SkipEmptyParts);
        QString chosen;
        for (const QString& url : urls) {
            if (url.startsWith(QStringLiteral("http://"))) { chosen = url; break; }
        }
        if (chosen.isEmpty() && !urls.isEmpty()) chosen = urls.first();
        const QUrl url(chosen);
        const QString host = url.host().isEmpty() ? sender.toString() : url.host();
        if (host.isEmpty()) continue;
        if (uuid.isEmpty()) uuid = QStringLiteral("manual:%1").arg(host);

        auto existing = devices_.find(uuid);
        if (existing == devices_.end()) {
            OnvifDevice device;
            device.uuid = uuid;
            device.host = host;
            device.port = url.port(80);
            device.xaddr = chosen;
            device.scopes = scopes;
            device.status = OnvifDevice::Discovered;
            devices_.insert(uuid, device);
            emit deviceFound(device);
            enqueueEnrichment(uuid);
        } else if (existing->host.isEmpty()) {
            existing->host = host;
            existing->port = url.port(80);
            existing->xaddr = chosen;
            emit deviceUpdated(*existing);
        }
    }
}

void OnvifService::enqueueEnrichment(const QString& uuid) {
    if (!enrichQueue_.contains(uuid)) enrichQueue_.enqueue(uuid);
    processEnrichment();
}

void OnvifService::processEnrichment() {
    if (enriching_ || enrichQueue_.isEmpty()) return;
    currentUuid_ = enrichQueue_.dequeue();
    auto device = devices_.find(currentUuid_);
    if (device == devices_.end()) {
        currentUuid_.clear();
        QTimer::singleShot(0, this, &OnvifService::processEnrichment);
        return;
    }
    enriching_ = true;
    stage_ = 0;
    profileIndex_ = 0;
    resolvedProfiles_ = 0;
    device->status = OnvifDevice::Enriching;
    device->error.clear();
    emit deviceUpdated(*device);
    fetchTime();
}

void OnvifService::fetchTime() {
    const QString uuid = currentUuid_;
    const auto device = devices_.find(uuid);
    if (device == devices_.end()) { finishEnrichment(OnvifDevice::Failed, QStringLiteral("设备已移除")); return; }
    const QString url = serviceUrl(*device);
    const QByteArray body = soapEnvelope(QStringLiteral("<tds:GetSystemDateAndTime/>"), false);
    requestSoap(url, body, QStringLiteral("http://www.onvif.org/ver10/device/wsdl/GetSystemDateAndTime"),
                [this, uuid](int status, const QByteArray& data) {
        if (currentUuid_ != uuid) return;
        if (status == 200) {
            const XmlNode root = parseXml(data);
            const XmlNode* utc = path(root, {"Envelope", "Body", "GetSystemDateAndTimeResponse",
                                             "SystemDateAndTime", "UTCDateTime"});
            if (utc) {
                const int year = intAt(*utc, {"Date", "Year"});
                const int month = intAt(*utc, {"Date", "Month"});
                const int day = intAt(*utc, {"Date", "Day"});
                const int hour = intAt(*utc, {"Time", "Hour"});
                const int minute = intAt(*utc, {"Time", "Minute"});
                const int second = intAt(*utc, {"Time", "Second"});
                const QDateTime deviceTime(QDate(year, month, day), QTime(hour, minute, second), Qt::UTC);
                if (deviceTime.isValid()) {
                    qint64 offset = deviceTime.toSecsSinceEpoch() - QDateTime::currentSecsSinceEpoch();
                    timeOffsetSec_ = static_cast<int>(qBound<qint64>(-86400, offset, 86400));
                }
            }
        }
        stage_ = 1;
        fetchDeviceInfo();
    });
}

void OnvifService::fetchDeviceInfo() {
    const QString uuid = currentUuid_;
    const auto device = devices_.find(uuid);
    if (device == devices_.end()) { finishEnrichment(OnvifDevice::Failed, QStringLiteral("设备已移除")); return; }
    const QString url = serviceUrl(*device);
    const QByteArray body = soapEnvelope(QStringLiteral("<tds:GetDeviceInformation/>"), true);
    requestSoap(url, body, QStringLiteral("http://www.onvif.org/ver10/device/wsdl/GetDeviceInformation"),
                [this, uuid](int status, const QByteArray& data) {
        if (currentUuid_ != uuid) return;
        if (status == 401 || status == 403) {
            finishEnrichment(OnvifDevice::NeedsAuth, QStringLiteral("ONVIF 认证失败，请检查 onvif.username/password"));
            return;
        }
        if (status != 200) {
            finishEnrichment(OnvifDevice::Failed, QStringLiteral("读取设备信息失败 (%1)").arg(status));
            return;
        }
        const XmlNode root = parseXml(data);
        const XmlNode* response = path(root, {"Envelope", "Body", "GetDeviceInformationResponse"});
        auto target = devices_.find(uuid);
        if (response && target != devices_.end()) {
            target->manufacturer = textAt(*response, {"Manufacturer"});
            target->model = textAt(*response, {"Model"});
            target->firmware = textAt(*response, {"FirmwareVersion"});
            target->serial = textAt(*response, {"SerialNumber"});
            emit deviceUpdated(*target);
        }
        stage_ = 2;
        fetchProfiles();
    });
}

void OnvifService::fetchProfiles() {
    const QString uuid = currentUuid_;
    const auto device = devices_.find(uuid);
    if (device == devices_.end()) { finishEnrichment(OnvifDevice::Failed, QStringLiteral("设备已移除")); return; }
    const QString url = serviceUrl(*device);
    const QByteArray body = soapEnvelope(QStringLiteral("<trt:GetProfiles/>"), true);
    requestSoap(url, body, QStringLiteral("http://www.onvif.org/ver10/media/wsdl/GetProfiles"),
                [this, uuid](int status, const QByteArray& data) {
        if (currentUuid_ != uuid) return;
        if (status == 401 || status == 403) {
            finishEnrichment(OnvifDevice::NeedsAuth, QStringLiteral("ONVIF 认证失败"));
            return;
        }
        if (status != 200) {
            finishEnrichment(OnvifDevice::Failed, QStringLiteral("读取码流配置失败 (%1)").arg(status));
            return;
        }
        const XmlNode root = parseXml(data);
        const XmlNode* response = path(root, {"Envelope", "Body", "GetProfilesResponse"});
        auto target = devices_.find(uuid);
        if (!response || target == devices_.end()) {
            finishEnrichment(OnvifDevice::Failed, QStringLiteral("设备未返回码流配置"));
            return;
        }
        target->profiles.clear();
        for (const XmlNode* profile : childElements(*response, "Profiles")) {
            OnvifProfile info;
            info.token = profile->attrs.value(QStringLiteral("token"));
            info.name = textAt(*profile, {"Name"});
            info.encoding = textAt(*profile, {"VideoEncoderConfiguration", "Encoding"});
            info.width = intAt(*profile, {"VideoEncoderConfiguration", "Resolution", "Width"});
            info.height = intAt(*profile, {"VideoEncoderConfiguration", "Resolution", "Height"});
            info.fps = qRound(textAt(*profile, {"VideoEncoderConfiguration", "RateControl", "FrameRateLimit"}).toDouble());
            if (info.token.isEmpty()) continue;
            if (info.name.isEmpty()) info.name = info.token;
            target->profiles.append(info);
        }
        if (target->profiles.isEmpty()) {
            finishEnrichment(OnvifDevice::Failed, QStringLiteral("设备没有可用的媒体配置"));
            return;
        }
        emit deviceUpdated(*target);
        profileIndex_ = 0;
        resolvedProfiles_ = 0;
        stage_ = 3;
        fetchStreamUri();
    });
}

void OnvifService::fetchStreamUri() {
    const QString uuid = currentUuid_;
    auto device = devices_.find(uuid);
    if (device == devices_.end()) { finishEnrichment(OnvifDevice::Failed, QStringLiteral("设备已移除")); return; }
    if (profileIndex_ >= device->profiles.size()) {
        if (resolvedProfiles_ == 0)
            finishEnrichment(OnvifDevice::Failed, QStringLiteral("无法获取 RTSP 地址"));
        else
            finishEnrichment(OnvifDevice::Ready);
        return;
    }
    const int index = profileIndex_;
    const QString token = device->profiles[index].token;
    const QString url = serviceUrl(*device);
    const QByteArray body = soapEnvelope(QStringLiteral(
        "<trt:GetStreamUri><trt:StreamSetup><tt:Stream>RTP-Unicast</tt:Stream>"
        "<tt:Transport><tt:Protocol>RTSP</tt:Protocol></tt:Transport></trt:StreamSetup>"
        "<trt:ProfileToken>%1</trt:ProfileToken></trt:GetStreamUri>").arg(xmlEscape(token)), true);
    requestSoap(url, body, QStringLiteral("http://www.onvif.org/ver10/media/wsdl/GetStreamUri"),
                [this, uuid, index](int status, const QByteArray& data) {
        if (currentUuid_ != uuid) return;
        auto target = devices_.find(uuid);
        if (target == devices_.end()) return;
        if (status == 200) {
            const XmlNode root = parseXml(data);
            QString uri = textAt(root, {"Envelope", "Body", "GetStreamUriResponse", "MediaUri", "Uri"});
            if (!uri.isEmpty()) {
                QUrl parsed(uri);
                if (!username_.isEmpty() && parsed.userName().isEmpty()) {
                    parsed.setUserName(username_);
                    parsed.setPassword(password_);
                }
                target->profiles[index].rtspUrl = parsed.toString(QUrl::FullyEncoded);
                ++resolvedProfiles_;
            }
        }
        ++profileIndex_;
        emit deviceUpdated(*target);
        fetchStreamUri();
    });
}

void OnvifService::finishEnrichment(int status, const QString& error) {
    auto device = devices_.find(currentUuid_);
    if (device != devices_.end()) {
        device->status = status;
        device->error = error;
        emit deviceUpdated(*device);
        if (status == OnvifDevice::NeedsAuth)
            emit logMessage(QStringLiteral("%1：%2").arg(device->host, error));
    }
    enriching_ = false;
    currentUuid_.clear();
    QTimer::singleShot(0, this, &OnvifService::processEnrichment);
}

QString OnvifService::serviceUrl(const OnvifDevice& device) const {
    if (device.xaddr.startsWith(QStringLiteral("http://")) ||
        device.xaddr.startsWith(QStringLiteral("https://"))) {
        return device.xaddr;
    }
    const int port = device.port > 0 ? device.port : 80;
    if (port == 80)
        return QStringLiteral("http://%1/onvif/device_service").arg(device.host);
    return QStringLiteral("http://%1:%2/onvif/device_service").arg(device.host).arg(port);
}

QByteArray OnvifService::securityHeader() const {
    if (username_.isEmpty()) return {};
    QByteArray nonce(16, 0);
    for (int offset = 0; offset < nonce.size(); offset += 4) {
        const quint32 value = QRandomGenerator::global()->generate();
        std::memcpy(nonce.data() + offset, &value, sizeof(value));
    }
    const QString created = QDateTime::currentDateTimeUtc()
                                .addSecs(timeOffsetSec_)
                                .toString(Qt::ISODate);
    const QByteArray digest = QCryptographicHash::hash(
        nonce + created.toUtf8() + password_.toUtf8(), QCryptographicHash::Sha1).toBase64();
    return QStringLiteral(
        "<wsse:Security s:mustUnderstand=\"1\">"
        "<wsse:UsernameToken>"
        "<wsse:Username>%1</wsse:Username>"
        "<wsse:Password Type=\"http://docs.oasis-open.org/wss/2004/01/"
        "oasis-200401-wss-username-token-profile-1.0#PasswordDigest\">%2</wsse:Password>"
        "<wsse:Nonce EncodingType=\"http://docs.oasis-open.org/wss/2004/01/"
        "oasis-200401-wss-soap-message-security-1.0#Base64Binary\">%3</wsse:Nonce>"
        "<wsu:Created>%4</wsu:Created>"
        "</wsse:UsernameToken></wsse:Security>")
        .arg(xmlEscape(username_), QString::fromLatin1(digest),
             QString::fromLatin1(nonce.toBase64()), created)
        .toUtf8();
}

QByteArray OnvifService::soapEnvelope(const QString& body, bool withAuth) const {
    const QByteArray security = withAuth ? securityHeader() : QByteArray();
    return QStringLiteral(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" "
        "xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\" "
        "xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\" "
        "xmlns:tt=\"http://www.onvif.org/ver10/schema\" "
        "xmlns:wsse=\"http://docs.oasis-open.org/wss/2004/01/"
        "oasis-200401-wss-wssecurity-secext-1.0.xsd\" "
        "xmlns:wsu=\"http://docs.oasis-open.org/wss/2004/01/"
        "oasis-200401-wss-wssecurity-utility-1.0.xsd\">"
        "<s:Header>%1</s:Header><s:Body>%2</s:Body></s:Envelope>")
        .arg(QString::fromUtf8(security), body)
        .toUtf8();
}

void OnvifService::requestSoap(const QString& url, const QByteArray& body, const QString& action,
                               ReplyHandler handler) {
    if (!nam_) { if (handler) handler(0, {}); return; }
    QNetworkRequest request{QUrl(url)};
    request.setHeader(QNetworkRequest::ContentTypeHeader,
                      QStringLiteral("application/soap+xml; charset=utf-8; action=\"%1\"").arg(action));
    request.setRawHeader("SOAPAction", QStringLiteral("\"%1\"").arg(action).toUtf8());
    QNetworkReply* reply = nam_->post(request, body);
    auto* watchdog = new QTimer(reply);
    watchdog->setSingleShot(true);
    connect(watchdog, &QTimer::timeout, reply, &QNetworkReply::abort);
    watchdog->start(5000);
    connect(reply, &QNetworkReply::sslErrors, reply,
            [reply](const QList<QSslError>& errors) {
        Q_UNUSED(errors);
        reply->ignoreSslErrors();
    });
    connect(reply, &QNetworkReply::finished, this, [reply, watchdog, handler]() {
        watchdog->stop();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray data = reply->readAll();
        reply->deleteLater();
        if (handler) handler(status, data);
    });
}
