#pragma once
// Wire protocol v1.0. Top-level fields are shared by every message; extra
// types keep the same envelope so old devices stay compatible.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>

#include "json.hpp"

namespace wd {
namespace proto {

constexpr const char* kVersion = "1.0";

constexpr const char* kDeviceStatus   = "device_status";
constexpr const char* kOtaCmd         = "ota_cmd";
constexpr const char* kOtaAck         = "ota_ack";
constexpr const char* kOtaProgress    = "ota_progress";
constexpr const char* kOtaResult      = "ota_result";
constexpr const char* kCfgGet         = "cfg_get";
constexpr const char* kCfgReport      = "cfg_report";
constexpr const char* kCfgSet         = "cfg_set";
constexpr const char* kCfgAck         = "cfg_ack";
constexpr const char* kModelUpdate    = "model_update";
constexpr const char* kModelAck       = "model_ack";
constexpr const char* kModelProgress  = "model_progress";
constexpr const char* kModelResult    = "model_result";
constexpr const char* kAppRestart     = "app_restart";
constexpr const char* kCmdAck         = "cmd_ack";
constexpr const char* kDeviceAlarm    = "device_alarm";
constexpr const char* kPing           = "ping";
constexpr const char* kPong           = "pong";

constexpr int kErrOk           = 0;
constexpr int kErrMd5          = 1;
constexpr int kErrTimeout      = 2;
constexpr int kErrDiskSpace    = 3;
constexpr int kErrWrite        = 4;
constexpr int kErrVersionCheck = 5;

inline int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

inline std::string newId() {
    static std::atomic<uint64_t> counter{0};
    const uint64_t n = counter.fetch_add(1) + 1;
    const uint64_t t = static_cast<uint64_t>(nowMs());
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%llx%llx",
                  static_cast<unsigned long long>(t),
                  static_cast<unsigned long long>(n * 0x9E3779B97F4A7C15ull));
    return std::string(buf);
}

inline Json envelope(const std::string& msgType, const std::string& devId,
                     const Json& data, const std::string& msgId = "") {
    Json j = Json::object();
    j.set("msg_type", msgType);
    j.set("dev_id", devId);
    j.set("ts", nowMs());
    j.set("proto_ver", std::string(kVersion));
    if (!msgId.empty()) j.set("msg_id", msgId);
    j.set("data", data.isNull() ? Json::object() : data);
    return j;
}

inline bool parse(const std::string& text, Json* out, std::string* err) {
    const Json j = Json::parse(text, err);
    if (!j.isObject()) {
        if (err && err->empty()) *err = "message is not a JSON object";
        return false;
    }
    *out = j;
    return true;
}

inline bool validate(const Json& msg, std::string* err) {
    if (!msg.get("msg_type").isString() || !msg.get("dev_id").isString() ||
        !msg.get("ts").isNumber() || msg.get("proto_ver").str() != kVersion) {
        if (err) *err = "invalid common fields (msg_type/dev_id/ts/proto_ver)";
        return false;
    }
    return true;
}

} // namespace proto
} // namespace wd
