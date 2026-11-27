#pragma once
// Device side: one long-lived WS connection, periodic status/heartbeat,
// command routing and Qt process supervision. No IPC with the Qt application.
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "../common/net.hpp"
#include "../common/proto.hpp"
#include "../common/util.hpp"
#include "../common/ws.hpp"
#include "config.hpp"
#include "process.hpp"
#include "sysinfo.hpp"
#include "updater.hpp"

namespace wd {
namespace device {

class Watchdog {
public:
    Watchdog() : proc_(cfg_) {}

    bool init(const std::string& configPath, std::string* err);
    int run();
    void requestStop() { running_.store(false); }
    bool stopped() const { return !running_.load(); }

private:
    void heartbeatLoop();
    void send(const Json& message);
    void sendStatus();
    void onMessage(const Json& message);
    bool connectOnce(std::shared_ptr<ws::Connection>* out, std::string* err);

    Config cfg_;
    Url server_;
    VersionStore versions_;
    ProcessManager proc_;
    SysInfo sysinfo_;
    std::unique_ptr<Updater> updater_;
    std::atomic<bool> running_{false};
    std::mutex connMtx_;
    std::shared_ptr<ws::Connection> conn_;
};

inline bool Watchdog::init(const std::string& configPath, std::string* err) {
    if (!cfg_.load(configPath, err)) return false;
    if (!cfg_.logFile.empty()) {
        (void)ensureDir(dirName(cfg_.logFile), nullptr);
        setLogFile(cfg_.logFile);
    }
    if (!parseUrl(cfg_.serverUrl, &server_, err)) return false;
    if (server_.scheme != "ws") {
        if (err) *err = "only ws:// is supported in-tree; terminate TLS with a reverse proxy for wss://";
        return false;
    }
    for (const auto& dir : {cfg_.paths.stateRoot, cfg_.paths.backupRoot,
                            cfg_.paths.downloadRoot}) {
        if (!ensureDir(dir, err)) return false;
    }
    std::string recoveryError;
    if (!Transaction::recover(joinPath(cfg_.paths.stateRoot, "pending.json"),
                              &recoveryError))
        logError("startup recovery failed: " + recoveryError);
    if (!versions_.load(cfg_.versionFile, err)) return false;

    updater_.reset(new Updater(cfg_, versions_, proc_,
                               [this](const Json& m) { send(m); }));
    logInfo("watchdog " + cfg_.deviceId + " ready, server=" + cfg_.serverUrl);
    return true;
}

inline void Watchdog::send(const Json& message) {
    std::lock_guard<std::mutex> lk(connMtx_);
    if (!conn_ || !conn_->isOpen()) {
        logWarn("message dropped (offline): " + message.get("msg_type").str());
        return;
    }
    std::string error;
    if (!conn_->sendText(message.dump(), &error))
        logWarn("send failed: " + error);
}

inline void Watchdog::sendStatus() {
    const int64_t started = proc_.startedAtMs();
    const int64_t uptime = started > 0 ? (steadyMs() - started) / 1000 : 0;
    Json data = sysinfo_.collect(cfg_, versions_, proc_.alive(), uptime,
                                 proc_.restarts());
    data.set("updating", Json(updater_ ? updater_->busy() : false));
    send(proto::envelope(proto::kDeviceStatus, cfg_.deviceId, data));
}

inline void Watchdog::onMessage(const Json& message) {
    std::string error;
    if (!proto::validate(message, &error)) {
        logWarn("invalid message: " + error);
        return;
    }
    const std::string target = message.get("dev_id").str();
    if (!target.empty() && target != cfg_.deviceId) {
        logWarn("ignoring message for " + target);
        return;
    }
    const std::string type = message.get("msg_type").str();
    if (type == proto::kDeviceStatus || type == proto::kCfgReport ||
        type == proto::kCfgAck || type == proto::kOtaAck ||
        type == proto::kOtaProgress || type == proto::kOtaResult ||
        type == proto::kModelAck || type == proto::kModelProgress ||
        type == proto::kModelResult || type == proto::kCmdAck ||
        type == proto::kPong)
        return; // server-side / our own message types
    if (updater_->busy()) {
        logWarn("update in progress; ignoring " + type);
        return;
    }
    // Synchronous: the heartbeat thread keeps reporting during a long update,
    // and Qt is stopped/restarted by the updater itself.
    updater_->handle(message);
}

inline bool Watchdog::connectOnce(std::shared_ptr<ws::Connection>* out,
                                  std::string* err) {
    net::Socket fd = net::kInvalidSocket;
    if (!net::connectTo(server_.host, server_.port, 5000, &fd, err)) return false;
    auto conn = std::make_shared<ws::Connection>(fd, true);
    if (!conn->handshakeClient(server_.host, server_.path, cfg_.token, err)) {
        conn->close();
        return false;
    }
    *out = conn;
    return true;
}

inline void Watchdog::heartbeatLoop() {
    const int intervalMs = cfg_.heartbeatS * 1000;
    int64_t next = 0;
    while (running_.load()) {
        const int64_t now = steadyMs();
        if (now >= next) {
            sendStatus();
            next = now + intervalMs;
        }
        // Do not touch the process mutex while an update owns the Qt lifecycle.
        if (updater_ && !updater_->busy()) proc_.tick(true);
        sleepMs(100);
    }
}

inline int Watchdog::run() {
    running_.store(true);
    for (int i = 0; i < cfg_.qt.startDelayS * 10 && running_.load(); ++i)
        sleepMs(100);
    if (cfg_.manageQt && running_.load()) {
        logInfo("starting Qt application after " + std::to_string(cfg_.qt.startDelayS) + "s");
        proc_.start();
    }
    std::thread heartbeat(&Watchdog::heartbeatLoop, this);

    int backoff = cfg_.reconnectInitialMs;
    while (running_.load()) {
        std::string error;
        std::shared_ptr<ws::Connection> conn;
        if (connectOnce(&conn, &error)) {
            {
                std::lock_guard<std::mutex> lk(connMtx_);
                conn_ = conn;
            }
            logInfo("connected to " + cfg_.serverUrl);
            backoff = cfg_.reconnectInitialMs;
            sendStatus();
            while (running_.load()) {
                std::string text;
                const ws::Connection::Poll state = conn->poll(&text, &error);
                if (state == ws::Connection::Poll::Message) {
                    Json message;
                    if (proto::parse(text, &message, &error)) onMessage(message);
                    else logWarn("bad JSON: " + error);
                } else if (state == ws::Connection::Poll::Timeout) {
                    if (!conn->isOpen()) break;
                } else {
                    break;
                }
            }
            {
                std::lock_guard<std::mutex> lk(connMtx_);
                conn_.reset();
            }
            logWarn("disconnected: " + (error.empty() ? std::string("peer closed") : error));
        } else {
            logWarn("connection failed: " + (error.empty() ? std::string("unknown") : error));
        }
        if (!running_.load()) break;
        int waited = 0;
        while (waited < backoff && running_.load()) {
            const int step = waited + 100 <= backoff ? 100 : backoff - waited;
            sleepMs(step);
            waited += step;
        }
        backoff = backoff * 2 > cfg_.reconnectMaxMs ? cfg_.reconnectMaxMs : backoff * 2;
    }

    running_.store(false);
    if (heartbeat.joinable()) heartbeat.join();
    if (cfg_.manageQt) proc_.stop();
    net::cleanup();
    return 0;
}

} // namespace device
} // namespace wd
