#pragma once
// Single-port server: device WebSocket connections + browser HTTP console/API.
// One source tree shared with the device watchdog; role is picked by WD_ROLE.
// Worker threads hold a shared_ptr to the state, so shutdown cannot leave
// dangling references.  recursive_mutex keeps the message-router simple (this
// is a management server: a handful of messages per second at most).
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../common/net.hpp"
#include "../common/proto.hpp"
#include "../common/util.hpp"
#include "../common/ws.hpp"
#include "console.hpp"

namespace wd {
namespace server {

class WsServer {
public:
    struct Options {
        int port = 9000;
        std::string token;
        int offlineAfterS = 30;
        size_t historySize = 180;   // heartbeats kept per device (for charts)
        size_t logSize = 400;
    };

    ~WsServer() {
        if (listenFd_ != net::kInvalidSocket) net::closeSocket(listenFd_);
    }

    bool start(const Options& opt, std::string* err) {
        state_ = std::make_shared<Shared>();
        state_->token = opt.token;
        state_->offlineAfterS = opt.offlineAfterS > 0 ? opt.offlineAfterS : 30;
        state_->historySize = opt.historySize ? opt.historySize : 180;
        state_->logSize = opt.logSize ? opt.logSize : 400;
        return net::listenOn(opt.port, &listenFd_, err);
    }

    // Backward-compatible overload used by the original main.cpp.
    bool start(int port, const std::string& token, int offlineAfterS,
               std::string* err) {
        Options opt;
        opt.port = port;
        opt.token = token;
        opt.offlineAfterS = offlineAfterS;
        return start(opt, err);
    }

    int run();
    void requestStop();

private:
    struct Sample {
        int64_t ts = 0;
        double cpu = 0;
        double memUsedMb = 0;
        double memTotalMb = 0;
        double npu = 0;
        bool npuAvail = false;
    };

    struct CommandRecord {
        std::string msgId;
        std::string devId;
        std::string msgType;
        int64_t sentMs = 0;
        int64_t updatedMs = 0;
        std::string state = "sent";   // sent | acked | progress | done | failed
        double progress = 0;
        std::string stage;
        std::string detail;
    };

    struct AlarmRecord {
        int64_t ts = 0;
        std::string devId;
        std::string level;
        std::string text;
    };

    struct DeviceInfo {
        std::string devId;
        std::string peer;
        std::string alias;
        int64_t firstSeenMs = 0;
        int64_t lastSeenMs = 0;
        Json status;                          // latest device_status.data
        Json config;                          // latest cfg_report.data.config (redacted)
        std::deque<Sample> history;
        std::vector<std::string> recent;      // recent non-status messages
        std::shared_ptr<ws::Connection> conn;
    };

    struct Shared {
        std::recursive_mutex mtx;
        std::map<std::string, DeviceInfo> devices;
        std::map<std::string, CommandRecord> commands;   // key = msg_id
        std::deque<std::string> commandOrder;            // oldest -> newest
        std::deque<AlarmRecord> alarms;
        std::vector<std::string> logs;
        std::string token;
        int offlineAfterS = 30;
        size_t historySize = 180;
        size_t logSize = 400;
        std::atomic<bool> running{true};
    };

    static bool waitAcceptable(net::Socket fd, int timeoutMs);

    // -----------------------------------------------------------------------
    // State helpers (called with the recursive lock already held where noted)
    // -----------------------------------------------------------------------
    static void addLogLocked(const std::shared_ptr<Shared>& st,
                             const std::string& text) {
        st->logs.push_back("[" + std::to_string(proto::nowMs()) + "] " + text);
        while (st->logs.size() > st->logSize) st->logs.erase(st->logs.begin());
    }
    static void addLog(const std::shared_ptr<Shared>& st, const std::string& text) {
        { std::lock_guard<std::recursive_mutex> lk(st->mtx); addLogLocked(st, text); }
        logInfo(text);
    }
    static void addAlarmLocked(const std::shared_ptr<Shared>& st,
                               const std::string& devId, const std::string& level,
                               const std::string& text) {
        AlarmRecord a;
        a.ts = proto::nowMs(); a.devId = devId; a.level = level; a.text = text;
        st->alarms.push_back(std::move(a));
        while (st->alarms.size() > 200) st->alarms.pop_front();
    }

    static bool onlineLocked(const std::shared_ptr<Shared>& st,
                             const DeviceInfo& d, int64_t now) {
        return (now - d.lastSeenMs) <= static_cast<int64_t>(st->offlineAfterS) * 1000;
    }

    static Json sampleJson(const Sample& s) {
        Json j = Json::object();
        j.set("ts", Json(s.ts));
        j.set("cpu", Json(s.cpu));
        j.set("mem_used_mb", Json(s.memUsedMb));
        j.set("mem_total_mb", Json(s.memTotalMb));
        j.set("npu", Json(s.npu));
        j.set("npu_available", Json(s.npuAvail));
        return j;
    }

    static Json commandJson(const CommandRecord& c) {
        Json j = Json::object();
        j.set("msg_id", Json(c.msgId));
        j.set("dev_id", Json(c.devId));
        j.set("msg_type", Json(c.msgType));
        j.set("sent_ms", Json(c.sentMs));
        j.set("updated_ms", Json(c.updatedMs));
        j.set("state", Json(c.state));
        j.set("progress", Json(c.progress));
        j.set("stage", Json(c.stage));
        j.set("detail", Json(c.detail));
        return j;
    }

    static Json devicesJson(const std::shared_ptr<Shared>& st) {
        Json list = Json::array();
        const int64_t now = proto::nowMs();
        std::lock_guard<std::recursive_mutex> lk(st->mtx);
        for (const auto& kv : st->devices) {
            const DeviceInfo& d = kv.second;
            Json item = Json::object();
            item.set("dev_id", Json(kv.first));
            item.set("alias", Json(d.alias));
            item.set("peer", Json(d.peer));
            item.set("online", Json(onlineLocked(st, d, now)));
            item.set("last_seen_ms", Json(d.lastSeenMs));
            item.set("first_seen_ms", Json(d.firstSeenMs));
            item.set("has_connection", Json(d.conn != nullptr && d.conn->isOpen()));
            item.set("history_count", Json(static_cast<int>(d.history.size())));
            item.set("status", d.status.isNull() ? Json::object() : d.status.clone());
            list.push(std::move(item));
        }
        return list;
    }

    static Json detailJson(const std::shared_ptr<Shared>& st,
                           const std::string& devId) {
        Json out = Json::object();
        std::lock_guard<std::recursive_mutex> lk(st->mtx);
        auto it = st->devices.find(devId);
        if (it == st->devices.end()) {
            out.set("found", Json(false));
            return out;
        }
        const DeviceInfo& d = it->second;
        out.set("found", Json(true));
        out.set("dev_id", Json(d.devId));
        out.set("alias", Json(d.alias));
        out.set("peer", Json(d.peer));
        out.set("last_seen_ms", Json(d.lastSeenMs));
        out.set("status", d.status.isNull() ? Json::object() : d.status.clone());
        out.set("config", d.config.isNull() ? Json::object() : d.config.clone());

        Json history = Json::array();
        for (const Sample& s : d.history) history.push(sampleJson(s));
        out.set("history", std::move(history));

        Json recent = Json::array();
        for (const std::string& line : d.recent) recent.push(Json(line));
        out.set("recent", std::move(recent));

        Json cmds = Json::array();
        for (const std::string& id : st->commandOrder) {
            auto ci = st->commands.find(id);
            if (ci != st->commands.end() && ci->second.devId == devId)
                cmds.push(commandJson(ci->second));
        }
        out.set("commands", std::move(cmds));
        return out;
    }

    static Json commandsJson(const std::shared_ptr<Shared>& st) {
        Json list = Json::array();
        std::lock_guard<std::recursive_mutex> lk(st->mtx);
        for (const std::string& id : st->commandOrder) {
            auto it = st->commands.find(id);
            if (it != st->commands.end()) list.push(commandJson(it->second));
        }
        return list;
    }

    static Json alarmsJson(const std::shared_ptr<Shared>& st) {
        Json list = Json::array();
        std::lock_guard<std::recursive_mutex> lk(st->mtx);
        for (const AlarmRecord& a : st->alarms) {
            Json j = Json::object();
            j.set("ts", Json(a.ts));
            j.set("dev_id", Json(a.devId));
            j.set("level", Json(a.level));
            j.set("text", Json(a.text));
            list.push(std::move(j));
        }
        return list;
    }

    static bool sendTo(const std::shared_ptr<Shared>& st, const std::string& devId,
                       const Json& message, std::string* err) {
        std::shared_ptr<ws::Connection> conn;
        {
            std::lock_guard<std::recursive_mutex> lk(st->mtx);
            auto it = st->devices.find(devId);
            if (it == st->devices.end() || !it->second.conn ||
                !it->second.conn->isOpen()) {
                if (err) *err = "device is offline";
                return false;
            }
            conn = it->second.conn;
        }
        return conn->sendText(message.dump(), err);
    }

    // Find the most recent still-active command for a device. Used to correlate
    // progress/result messages that do not carry a msg_id (see updater.hpp).
    static std::string activeCommandLocked(const std::shared_ptr<Shared>& st,
                                           const std::string& devId) {
        for (auto it = st->commandOrder.rbegin(); it != st->commandOrder.rend(); ++it) {
            auto ci = st->commands.find(*it);
            if (ci == st->commands.end()) continue;
            if (ci->second.devId != devId) continue;
            const std::string& s = ci->second.state;
            if (s == "sent" || s == "acked" || s == "progress") return ci->first;
        }
        return "";
    }

    static bool isAckType(const std::string& t) {
        return t == proto::kOtaAck || t == proto::kCfgAck ||
               t == proto::kModelAck;
    }
    static bool isProgressType(const std::string& t) {
        return t == proto::kOtaProgress || t == proto::kModelProgress;
    }
    static bool isResultType(const std::string& t) {
        return t == proto::kOtaResult || t == proto::kModelResult ||
               t == proto::kCmdAck;
    }

    // Route one device message into the shared state. Returns a short log line
    // (empty when the message was a routine heartbeat).
    static std::string routeMessage(const std::shared_ptr<Shared>& st,
                                    const std::shared_ptr<ws::Connection>& conn,
                                    const std::string& peer, const Json& msg) {
        const std::string id = msg.get("dev_id").str();
        const std::string devId = id.empty() ? peer : id;
        const std::string type = msg.get("msg_type").str();
        const Json data = msg.get("data");
        const int64_t now = proto::nowMs();
        std::string logLine;

        std::lock_guard<std::recursive_mutex> lk(st->mtx);
        DeviceInfo& info = st->devices[devId];
        if (info.devId.empty()) {
            info.devId = devId;
            info.peer = peer;
            info.firstSeenMs = now;
        }
        info.peer = peer;
        info.lastSeenMs = now;
        info.conn = conn;

        if (type == proto::kDeviceStatus) {
            info.status = data.isObject() ? data.clone() : Json::object();
            Sample s;
            s.ts = now;
            s.cpu = data.get("cpu_usage").num();
            s.memUsedMb = data.get("mem_used_mb").num();
            s.memTotalMb = data.get("mem_total_mb").num();
            s.npu = data.get("npu_usage").num();
            s.npuAvail = data.get("npu_available").boolean();
            info.history.push_back(s);
            while (info.history.size() > st->historySize) info.history.pop_front();
            return logLine;   // heartbeat: no per-message log
        }

        if (type == proto::kCfgReport) {
            Json cfg = data.get("config");
            info.config = cfg.isObject() ? cfg.clone() : Json::object();
            logLine = "[" + devId + "] cfg_report received";
        } else if (type == proto::kDeviceAlarm) {
            const std::string level = data.get("level").str("warn");
            const std::string text = data.get("text").str();
            addAlarmLocked(st, devId, level, text);
            logLine = "[" + devId + "] alarm [" + level + "] " + text;
        } else if (isAckType(type) || isProgressType(type) || isResultType(type)) {
            std::string cmdId = msg.get("msg_id").str();
            if (cmdId.empty()) cmdId = activeCommandLocked(st, devId);
            auto ci = st->commands.find(cmdId);
            if (ci != st->commands.end()) {
                CommandRecord& c = ci->second;
                c.updatedMs = now;
                if (isAckType(type)) {
                    const Json accept = data.get("accept");
                    c.state = (accept.isBool() && !accept.boolean()) ? "failed" : "acked";
                    c.detail = data.get("reason").str();
                } else if (isProgressType(type)) {
                    c.state = "progress";
                    c.progress = data.get("progress").num(c.progress);
                    c.stage = data.get("stage").str(c.stage);
                    c.detail = "recv_bytes=" + std::to_string(data.get("recv_bytes").integer());
                } else {
                    const Json ok = data.get("success");
                    c.state = (ok.isBool() && !ok.boolean()) ? "failed" : "done";
                    c.progress = 100;
                    c.stage = "done";
                    c.detail = data.get("err_msg").str(data.get("reason").str());
                }
            }
            logLine = "[" + devId + "] " + type +
                      (cmdId.empty() ? std::string() : " (" + cmdId + ")") +
                      " " + text_head(msg.dump(), 240);
        } else {
            logLine = "[" + devId + "] " + type + " " + text_head(msg.dump(), 240);
        }

        if (!logLine.empty()) {
            info.recent.push_back("[" + std::to_string(now) + "] " + logLine);
            while (info.recent.size() > 60)
                info.recent.erase(info.recent.begin());
            addLogLocked(st, logLine);
        }
        return logLine;
    }

    static std::string text_head(const std::string& s, size_t n) {
        return s.size() <= n ? s : s.substr(0, n) + "...";
    }

    // -----------------------------------------------------------------------
    // HTTP
    // -----------------------------------------------------------------------
    static void httpResponse(net::Socket fd, int status, const std::string& statusText,
                             const std::string& contentType, const std::string& body) {
        const std::string head =
            "HTTP/1.1 " + std::to_string(status) + " " + statusText + "\r\n" +
            "Content-Type: " + contentType + "\r\n" +
            "Content-Length: " + std::to_string(body.size()) + "\r\n" +
            "Connection: close\r\n" +
            "Access-Control-Allow-Origin: *\r\n\r\n";
        net::sendAll(fd, head + body, nullptr);
        net::closeSocket(fd);
    }

    static std::string queryValue(const std::string& target, const std::string& key) {
        const size_t q = target.find('?');
        if (q == std::string::npos) return "";
        const std::string query = target.substr(q + 1);
        for (const std::string& part : split(query, '&')) {
            const size_t eq = part.find('=');
            if (eq == std::string::npos) continue;
            if (part.substr(0, eq) == key) return part.substr(eq + 1);
        }
        return "";
    }

    static void httpThread(const std::shared_ptr<Shared>& st, net::Socket fd,
                           const std::string& head, const std::string& remainder) {
        const size_t lineEnd = head.find("\r\n");
        const std::string firstLine = lineEnd == std::string::npos ? head : head.substr(0, lineEnd);
        const auto parts = split(firstLine, ' ');
        const std::string method = parts.empty() ? "GET" : parts[0];
        const std::string target = parts.size() > 1 ? parts[1] : "/";
        const std::string path = target.substr(0, target.find('?'));

        std::string lengthText;
        ws::headerValue(head, "Content-Length", &lengthText);
        const size_t contentLength = trim(lengthText).empty()
            ? 0 : static_cast<size_t>(std::atoll(trim(lengthText).c_str()));
        std::string body = remainder;
        if (body.size() > contentLength) body.resize(contentLength);
        while (body.size() < contentLength) {
            char buf[4096];
            int got = 0;
            std::string error;
            const net::RecvStatus r =
                net::recvSome(fd, buf, static_cast<int>(sizeof(buf)), &got, &error);
            if (r == net::RecvStatus::Ok) body.append(buf, static_cast<size_t>(got));
            else if (r == net::RecvStatus::Timeout) continue;
            else break;
        }

        const std::string kJson = "application/json; charset=utf-8";
        if (method == "GET" && (path == "/" || path == "/index.html")) {
            httpResponse(fd, 200, "OK", "text/html; charset=utf-8", console::page());
            return;
        }
        if (method == "GET" && path == "/api/devices") {
            httpResponse(fd, 200, "OK", kJson, devicesJson(st).dump()); return;
        }
        if (method == "GET" && path == "/api/detail") {
            httpResponse(fd, 200, "OK", kJson,
                         detailJson(st, queryValue(target, "dev_id")).dump()); return;
        }
        if (method == "GET" && path == "/api/commands") {
            httpResponse(fd, 200, "OK", kJson, commandsJson(st).dump()); return;
        }
        if (method == "GET" && path == "/api/alarms") {
            httpResponse(fd, 200, "OK", kJson, alarmsJson(st).dump()); return;
        }
        if (method == "GET" && path == "/api/log") {
            Json out = Json::object();
            Json lines = Json::array();
            { std::lock_guard<std::recursive_mutex> lk(st->mtx);
              for (const std::string& line : st->logs) lines.push(Json(line)); }
            out.set("lines", std::move(lines));
            httpResponse(fd, 200, "OK", kJson, out.dump()); return;
        }
        if (method == "POST" && path == "/api/send") {
            Json result = Json::object();
            std::string error;
            const Json request = Json::parse(body, &error);
            const std::string devId = request.get("dev_id").str();
            const std::string type = request.get("msg_type").str();
            if (!request.isObject() || devId.empty() || type.empty()) {
                result.set("ok", Json(false));
                result.set("error", Json(request.isObject()
                    ? std::string("dev_id and msg_type are required")
                    : "invalid JSON: " + error));
            } else {
                const std::string msgId = proto::newId();
                const Json message = proto::envelope(type, devId, request.get("data"), msgId);
                std::string sendError;
                const bool ok = sendTo(st, devId, message, &sendError);
                result.set("ok", Json(ok));
                result.set("msg_id", Json(msgId));
                if (!ok) result.set("error", Json(sendError));
                {
                    std::lock_guard<std::recursive_mutex> lk(st->mtx);
                    CommandRecord c;
                    c.msgId = msgId; c.devId = devId; c.msgType = type;
                    c.sentMs = proto::nowMs(); c.updatedMs = c.sentMs;
                    c.state = ok ? "sent" : "failed";
                    c.detail = ok ? "" : sendError;
                    st->commands[msgId] = c;
                    st->commandOrder.push_back(msgId);
                    while (st->commandOrder.size() > 200) {
                        st->commands.erase(st->commandOrder.front());
                        st->commandOrder.pop_front();
                    }
                }
                addLog(st, "send " + type + " -> " + devId +
                           " [" + msgId + "] " + (ok ? "ok" : "failed: " + sendError));
            }
            httpResponse(fd, 200, "OK", kJson, result.dump()); return;
        }
        if (method == "POST" && path == "/api/alias") {
            Json result = Json::object();
            std::string error;
            const Json request = Json::parse(body, &error);
            const std::string devId = request.get("dev_id").str();
            if (!request.isObject() || devId.empty()) {
                result.set("ok", Json(false));
                result.set("error", Json("dev_id is required"));
            } else {
                std::lock_guard<std::recursive_mutex> lk(st->mtx);
                auto it = st->devices.find(devId);
                if (it == st->devices.end()) {
                    result.set("ok", Json(false));
                    result.set("error", Json("unknown device"));
                } else {
                    it->second.alias = request.get("alias").str();
                    result.set("ok", Json(true));
                }
            }
            httpResponse(fd, 200, "OK", kJson, result.dump()); return;
        }
        httpResponse(fd, 404, "Not Found", "text/plain; charset=utf-8", "not found");
    }

    // -----------------------------------------------------------------------
    // Connections
    // -----------------------------------------------------------------------
    static void deviceThread(const std::shared_ptr<Shared>& st,
                             const std::shared_ptr<ws::Connection>& conn,
                             const std::string& peer) {
        std::string boundId;
        while (st->running.load()) {
            std::string text, error;
            const ws::Connection::Poll state = conn->poll(&text, &error);
            if (state == ws::Connection::Poll::Timeout) continue;
            if (state != ws::Connection::Poll::Message) break;

            Json message;
            if (!proto::parse(text, &message, &error)) {
                addLog(st, "bad JSON from " + peer + ": " + error);
                continue;
            }
            std::string id = message.get("dev_id").str();
            if (id.empty()) id = peer;
            if (boundId.empty()) boundId = id;
            (void)routeMessage(st, conn, peer, message); // logs inside
        }
        if (!boundId.empty()) {
            std::lock_guard<std::recursive_mutex> lk(st->mtx);
            auto it = st->devices.find(boundId);
            if (it != st->devices.end() && it->second.conn == conn)
                it->second.conn.reset();
        }
        addLog(st, "device disconnected: " + (boundId.empty() ? peer : boundId));
        conn->close();
    }

    static void clientThread(const std::shared_ptr<Shared>& st, net::Socket fd,
                             const std::string& peer) {
        std::string head, remainder, error;
        if (!ws::readHttpHead(fd, &head, &remainder, &error, 10000)) {
            net::closeSocket(fd);
            return;
        }
        std::string upgrade;
        ws::headerValue(head, "Upgrade", &upgrade);
        if (ws::lower(upgrade) == "websocket") {
            auto conn = std::make_shared<ws::Connection>(fd, false);
            conn->setBuffered(remainder);
            if (!conn->handshakeServer(head, st->token, &error)) {
                addLog(st, "handshake rejected from " + peer + ": " + error);
                conn->close();
                return;
            }
            addLog(st, "device connected from " + peer);
            deviceThread(st, conn, peer);
        } else {
            httpThread(st, fd, head, remainder);
        }
    }

    std::shared_ptr<Shared> state_;
    net::Socket listenFd_ = net::kInvalidSocket;
};

inline int WsServer::run() {
    while (state_->running.load()) {
        if (!waitAcceptable(listenFd_, 500)) continue;
        std::string peer;
        const net::Socket fd = net::acceptClient(listenFd_, &peer);
        if (fd == net::kInvalidSocket) continue;
        std::thread(&WsServer::clientThread, state_, fd, peer).detach();
    }
    return 0;
}

inline bool WsServer::waitAcceptable(net::Socket fd, int timeoutMs) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(fd, &set);
    timeval tv{};
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    const int rc = ::select(static_cast<int>(fd) + 1, &set, nullptr, nullptr, &tv);
    return rc > 0 && FD_ISSET(fd, &set) != 0;
}

inline void WsServer::requestStop() {
    if (!state_) return;
    state_->running.store(false);
    {
        std::lock_guard<std::recursive_mutex> lk(state_->mtx);
        for (auto& kv : state_->devices)
            if (kv.second.conn) kv.second.conn->close();
    }
    if (listenFd_ != net::kInvalidSocket) {
        net::closeSocket(listenFd_);
        listenFd_ = net::kInvalidSocket;
    }
}

} // namespace server
} // namespace wd
