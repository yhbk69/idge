#pragma once
// watchdog.json loader. Everything the watchdog needs is configured here;
// it never includes or links any file from the Qt application.
#include <map>
#include <string>
#include <vector>

#include "../common/json.hpp"
#include "../common/util.hpp"

namespace wd {
namespace device {

struct QtApp {
    std::string command;
    std::vector<std::string> args;
    std::string workDir;
    std::map<std::string, std::string> env;
    std::vector<std::string> unsetEnv;
    bool inheritEnv = true;
    int uid = -1;
    int gid = -1;
    int gracefulStopS = 5;
    int startDelayS = 3;
    int readyAfterS = 8;
    std::vector<int> restartBackoffS;
};

struct Paths {
    std::string base;
    std::string modelsRoot;
    std::string watchdogRoot;
    std::string backupRoot;
    std::string downloadRoot;
    std::string stateRoot;
};

struct Config {
    std::string deviceId;
    std::string serverUrl;
    std::string token;
    std::string configPath;
    std::string versionFile;
    std::string logFile;
    int heartbeatS = 10;
    int reconnectInitialMs = 1000;
    int reconnectMaxMs = 60000;
    bool manageQt = true;
    std::string checkConfigCommand;
    std::vector<std::string> allowedHosts;
    std::vector<std::string> allowedWritePrefixes;
    QtApp qt;
    Paths paths;

    bool load(const std::string& path, std::string* err);
};

inline std::string cfgStr(const Json& o, const std::string& key,
                          const std::string& def = "") {
    return o.get(key).isString() ? o.get(key).str() : def;
}
inline int cfgInt(const Json& o, const std::string& key, int def) {
    return o.get(key).isNumber() ? static_cast<int>(o.get(key).integer(def)) : def;
}
inline bool cfgBool(const Json& o, const std::string& key, bool def) {
    return o.get(key).isBool() ? o.get(key).boolean() : def;
}
inline std::vector<std::string> cfgStrings(const Json& o, const std::string& key) {
    std::vector<std::string> out;
    const Json a = o.get(key);
    if (!a.isArray()) return out;
    for (size_t i = 0; i < a.size(); ++i)
        if (a.at(i).isString()) out.push_back(a.at(i).str());
    return out;
}

inline bool Config::load(const std::string& path, std::string* err) {
    std::string text;
    if (!readFile(path, &text, err)) return false;
    const Json root = Json::parse(text, err);
    if (!root.isObject()) {
        if (err && err->empty()) *err = "watchdog config is not a JSON object";
        return false;
    }
    deviceId = cfgStr(root, "device_id");
    serverUrl = cfgStr(root, "server_url");
    token = cfgStr(root, "token");
    configPath = cfgStr(root, "config_path");
    versionFile = cfgStr(root, "version_file");
    logFile = cfgStr(root, "log_file");
    heartbeatS = cfgInt(root, "heartbeat_interval_s", 10);
    reconnectInitialMs = cfgInt(root, "reconnect_initial_ms", 1000);
    reconnectMaxMs = cfgInt(root, "reconnect_max_ms", 60000);
    manageQt = cfgBool(root, "manage_qt", true);
    checkConfigCommand = cfgStr(root, "check_config_command");
    allowedHosts = cfgStrings(root, "allowed_download_hosts");

    const Json pathsJson = root.get("paths");
    const std::string rootDir = cfgStr(pathsJson, "watchdog_root", "/opt/idge-watchdog");
    paths.watchdogRoot = rootDir;
    paths.base = cfgStr(pathsJson, "base", "/home/pi/cc/idge_work");
    paths.modelsRoot = cfgStr(pathsJson, "models_root", joinPath(paths.base, "model"));
    paths.backupRoot = cfgStr(pathsJson, "backup_root", joinPath(rootDir, "backup"));
    paths.downloadRoot = cfgStr(pathsJson, "download_root", joinPath(rootDir, "downloads"));
    paths.stateRoot = cfgStr(pathsJson, "state_root", joinPath(rootDir, "state"));

    const Json qtJson = root.get("qt");
    qt.command = cfgStr(qtJson, "command");
    qt.args = cfgStrings(qtJson, "args");
    qt.workDir = cfgStr(qtJson, "work_dir", paths.base);
    qt.inheritEnv = cfgBool(qtJson, "inherit_env", true);
    qt.uid = cfgInt(qtJson, "uid", -1);
    qt.gid = cfgInt(qtJson, "gid", -1);
    qt.gracefulStopS = cfgInt(qtJson, "graceful_stop_s", 5);
    qt.startDelayS = cfgInt(qtJson, "start_delay_s", 3);
    qt.readyAfterS = cfgInt(qtJson, "ready_after_s", 8);
    qt.unsetEnv = cfgStrings(qtJson, "unset_env");
    const Json envJson = qtJson.get("env");
    if (envJson.isObject()) {
        for (const auto& kv : envJson.members())
            if (kv.second->isString()) qt.env[kv.first] = kv.second->str();
    }
    const Json backoff = qtJson.get("restart_backoff_s");
    if (backoff.isArray()) {
        for (size_t i = 0; i < backoff.size(); ++i)
            if (backoff.at(i).isNumber())
                qt.restartBackoffS.push_back(static_cast<int>(backoff.at(i).integer()));
    }

    allowedWritePrefixes = cfgStrings(root, "allowed_write_prefixes");
    if (allowedWritePrefixes.empty()) {
        // Do not allow remote writes under the watchdog's own install tree by
        // default: version.json/state files are maintained locally.
        allowedWritePrefixes.push_back(paths.base);
        allowedWritePrefixes.push_back(paths.modelsRoot);
    }
    if (qt.restartBackoffS.empty()) qt.restartBackoffS = {1, 2, 5, 10, 30};

    if (deviceId.empty() || serverUrl.empty()) {
        if (err) *err = "device_id and server_url are required";
        return false;
    }
    if (configPath.empty()) {
        if (err) *err = "config_path is required";
        return false;
    }
    if (manageQt && qt.command.empty()) {
        if (err) *err = "qt.command is required when manage_qt is true";
        return false;
    }
    if (versionFile.empty()) versionFile = joinPath(paths.stateRoot, "version.json");
    if (checkConfigCommand.empty()) checkConfigCommand = qt.command;
    if (heartbeatS < 3) heartbeatS = 3;
    if (reconnectInitialMs < 200) reconnectInitialMs = 200;
    if (reconnectMaxMs < reconnectInitialMs) reconnectMaxMs = reconnectInitialMs;
    return true;
}

} // namespace device
} // namespace wd
