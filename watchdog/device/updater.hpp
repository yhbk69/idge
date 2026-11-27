#pragma once
// Remote command execution: config / model / application updates with
// pre-validation, backups, atomic replace, Qt restart and rollback.
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../common/http.hpp"
#include "../common/proto.hpp"
#include "config.hpp"
#include "process.hpp"
#include "sysinfo.hpp"

namespace wd {
namespace device {

inline bool runCommand(const std::vector<std::string>& argv, int timeoutS,
                       std::string* err) {
    if (argv.empty()) {
        if (err) *err = "empty command";
        return false;
    }
    std::vector<char*> args;
    for (const auto& s : argv) args.push_back(const_cast<char*>(s.c_str()));
    args.push_back(nullptr);
    const pid_t p = ::fork();
    if (p < 0) {
        if (err) *err = std::string("fork failed: ") + std::strerror(errno);
        return false;
    }
    if (p == 0) {
        ::execvp(args[0], args.data());
        _exit(127);
    }
    const int loops = timeoutS > 0 ? timeoutS * 10 : 100;
    for (int i = 0; i < loops; ++i) {
        int status = 0;
        const pid_t r = ::waitpid(p, &status, WNOHANG);
        if (r == p) {
            if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return true;
            if (err) *err = "command exited with " +
                            std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : -1);
            return false;
        }
        sleepMs(100);
    }
    (void)::kill(p, SIGKILL);
    int status = 0;
    (void)::waitpid(p, &status, 0);
    if (err) *err = "command timed out";
    return false;
}

inline void collectFiles(const std::string& dir, const std::string& relative,
                         std::vector<std::string>* out) {
    DIR* d = ::opendir(dir.c_str());
    if (!d) return;
    struct dirent* entry = nullptr;
    while ((entry = ::readdir(d)) != nullptr) {
        const std::string name(entry->d_name);
        if (name == "." || name == "..") continue;
        const std::string full = joinPath(dir, name);
        const std::string rel = relative.empty() ? name : joinPath(relative, name);
        struct stat st{};
        if (::stat(full.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) collectFiles(full, rel, out);
        else if (S_ISREG(st.st_mode)) out->push_back(rel);
    }
    ::closedir(d);
}

// Durable record of an in-flight update. If the watchdog or the board dies
// mid-update, the next boot rolls every file back before starting Qt.
class Transaction {
public:
    struct Entry {
        std::string target;
        std::string backup;
        bool existed = false;
    };

    bool begin(const Config& cfg, const std::string& kind) {
        cfg_ = &cfg;
        kind_ = kind;
        txid_ = std::to_string(proto::nowMs());
        backupDir_ = joinPath(cfg.paths.backupRoot, txid_);
        stateFile_ = joinPath(cfg.paths.stateRoot, "pending.json");
        if (!ensureDir(backupDir_, &error_) || !ensureDir(cfg.paths.stateRoot, &error_))
            return false;
        entries_.clear();
        return writeState();
    }
    bool add(const std::string& target) {
        std::string backup;
        const bool existed = fileExists(target);
        if (!backupFile(target, backupDir_, entries_.size(), &backup, &error_))
            return false;
        entries_.push_back({target, backup, existed});
        return writeState();
    }
    const std::string& error() const { return error_; }
    const std::string& id() const { return txid_; }

    void rollback() {
        for (const auto& e : entries_) {
            if (e.existed) {
                if (fileExists(e.backup)) (void)atomicReplace(e.backup, e.target, nullptr);
            } else {
                std::remove(e.target.c_str());
            }
        }
        finish();
    }
    void finish() { std::remove(stateFile_.c_str()); }

    static bool recover(const std::string& stateFile, std::string* err) {
        std::string text;
        if (!fileExists(stateFile)) return true;
        if (!readFile(stateFile, &text, err)) return false;
        Transaction tx;
        tx.stateFile_ = stateFile;
        const Json root = Json::parse(text, err);
        if (!root.isObject()) {
            if (err && err->empty()) *err = "invalid pending transaction file";
            return false;
        }
        const Json list = root.get("entries");
        if (list.isArray()) {
            for (size_t i = 0; i < list.size(); ++i) {
                const Json item = list.at(i);
                tx.entries_.push_back({item.get("target").str(),
                                       item.get("backup").str(),
                                       item.get("existed").boolean(false)});
            }
        }
        logWarn("Recovering interrupted update " + root.get("kind").str("?"));
        tx.rollback();
        return true;
    }

private:
    bool writeState() {
        Json root = Json::object();
        root.set("txid", Json(txid_));
        root.set("kind", Json(kind_));
        root.set("backup_dir", Json(backupDir_));
        Json list = Json::array();
        for (const auto& e : entries_) {
            Json item = Json::object();
            item.set("target", Json(e.target));
            item.set("backup", Json(e.backup));
            item.set("existed", Json(e.existed));
            list.push(std::move(item));
        }
        root.set("entries", std::move(list));
        return atomicWrite(stateFile_, root.pretty() + "\n", &error_);
    }
    const Config* cfg_ = nullptr;
    std::string kind_, txid_, backupDir_, stateFile_, error_;
    std::vector<Entry> entries_;
};

struct FileItem {
    std::string id;
    std::string path;
    std::string url;
    std::string md5;
    int64_t size = 0;
    std::string local;
};

class Updater {
public:
    using Sender = std::function<void(const Json&)>;

    Updater(const Config& cfg, VersionStore& versions, ProcessManager& proc, Sender sender)
        : cfg_(cfg), versions_(versions), proc_(proc), sender_(std::move(sender)) {}

    bool busy() const { return busy_.load(); }

    void handle(const Json& msg) {
        if (busy_.exchange(true)) {
            logWarn("update already running; rejecting " + msg.get("msg_type").str());
            return;
        }
        struct Reset {
            std::atomic<bool>& flag;
            explicit Reset(std::atomic<bool>& f) : flag(f) {}
            ~Reset() { flag.store(false); }
        };
        Reset reset(busy_);

        const std::string type = msg.get("msg_type").str();
        const std::string id = msg.get("msg_id").str();
        const Json data = msg.get("data");
        logInfo("command " + type + (id.empty() ? std::string() : " id=" + id));
        if (type == proto::kCfgGet)             cfgGet(id);
        else if (type == proto::kCfgSet)        cfgSet(id, data);
        else if (type == proto::kModelUpdate)   modelUpdate(id, data);
        else if (type == proto::kOtaCmd)        ota(id, data);
        else if (type == proto::kAppRestart)    appRestart(id, data);
        else if (type == proto::kPing) {
            send(proto::envelope(proto::kPong, cfg_.deviceId, Json::object(), id));
        }
    }

private:
    void send(const Json& msg) { sender_(msg); }

    void ack(const std::string& type, const std::string& id, bool ok,
             const std::string& reason) {
        Json data = Json::object();
        data.set("accept", Json(ok));
        data.set("reason", Json(reason));
        send(proto::envelope(type, cfg_.deviceId, data, id));
    }
    void result(const std::string& type, const std::string& id, bool ok,
                const std::string& version, int errCode, const std::string& errMsg) {
        Json data = Json::object();
        data.set("success", Json(ok));
        data.set("new_version", Json(version));
        data.set("err_code", Json(errCode));
        data.set("err_msg", Json(errMsg));
        send(proto::envelope(type, cfg_.deviceId, data, id));
    }
    void progress(const std::string& type, const std::string& stage,
                  double percent, int64_t bytes) {
        Json data = Json::object();
        data.set("progress", Json(percent));
        data.set("stage", Json(stage));
        data.set("recv_bytes", Json(bytes));
        send(proto::envelope(type, cfg_.deviceId, data));
    }

    bool resolveTarget(const std::string& raw, std::string* out, std::string* err) {
        std::string p = normalizePath(raw);
        const bool absolute = (!p.empty() && p[0] == '/') ||
                              (p.size() > 1 && p[1] == ':');
        if (!absolute) p = joinPath(cfg_.paths.base, p);
        for (const auto& prefix : cfg_.allowedWritePrefixes) {
            const std::string root = normalizePath(prefix);
            if (p == root || isUnder(p, root)) { *out = p; return true; }
        }
        if (err) *err = "target outside allowed_write_prefixes: " + p;
        return false;
    }

    bool validateConfig(const std::string& candidatePath, std::string* err) {
        if (cfg_.checkConfigCommand.empty()) {
            if (err) *err = "check_config_command is not configured";
            return false;
        }
        const std::vector<std::string> argv = {
            cfg_.checkConfigCommand, "--check-config", "--config", candidatePath
        };
        return runCommand(argv, 20, err);
    }

    bool restartQt(std::string* err) {
        if (!cfg_.manageQt) return true;
        proc_.stop();
        proc_.start();
        const int loops = cfg_.qt.readyAfterS > 0 ? cfg_.qt.readyAfterS * 10 : 80;
        for (int i = 0; i < loops; ++i) {
            sleepMs(100);
            if (!proc_.running()) {
                if (err) *err = "Qt app exited during startup verification";
                return false;
            }
        }
        return proc_.running();
    }

    void cfgGet(const std::string& id) {
        std::string text, error;
        if (!readFile(cfg_.configPath, &text, &error)) {
            ack(proto::kCfgAck, id, false, "cannot read config: " + error);
            return;
        }
        const Json config = Json::parse(text, &error);
        if (!config.isObject()) {
            ack(proto::kCfgAck, id, false, "config parse error: " + error);
            return;
        }
        Json data = Json::object();
        data.set("path", Json(cfg_.configPath));
        data.set("config_version", Json(versions_.configVersion()));
        data.set("config", redact(config));
        send(proto::envelope(proto::kCfgReport, cfg_.deviceId, data, id));
    }

    void cfgSet(const std::string& id, const Json& data) {
        Json candidate;
        std::string error;
        if (data.get("config").isObject()) {
            candidate = data.get("config").clone();
        } else if (data.get("patch").isObject()) {
            std::string text;
            if (!readFile(cfg_.configPath, &text, &error)) {
                ack(proto::kCfgAck, id, false, "cannot read current config: " + error);
                return;
            }
            const Json current = Json::parse(text, &error);
            if (!current.isObject()) {
                ack(proto::kCfgAck, id, false, "current config is invalid: " + error);
                return;
            }
            candidate = mergeJson(current.clone(), data.get("patch"));
        } else {
            ack(proto::kCfgAck, id, false, "data.config or data.patch object is required");
            return;
        }

        const std::string candidatePath = cfg_.configPath + ".candidate";
        const std::string content = candidate.pretty() + "\n";
        if (!atomicWrite(candidatePath, content, &error)) {
            ack(proto::kCfgAck, id, false, "cannot stage config: " + error);
            return;
        }
        // Reuse the Qt application's own validator before touching the real file.
        if (!validateConfig(candidatePath, &error)) {
            std::remove(candidatePath.c_str());
            ack(proto::kCfgAck, id, false, "config validation failed: " + error);
            return;
        }
        ack(proto::kCfgAck, id, true, "validated; applying");

        const bool restart = data.get("restart").isBool() ? data.get("restart").boolean() : true;
        const std::string backup = cfg_.configPath + ".bak";
        if (fileExists(cfg_.configPath) && !copyFile(cfg_.configPath, backup, &error)) {
            ack(proto::kCfgAck, id, false, "backup failed: " + error);
            return;
        }
        if (!atomicWrite(cfg_.configPath, content, &error)) {
            std::remove(candidatePath.c_str());
            ack(proto::kCfgAck, id, false, "config write failed: " + error);
            return;
        }
        std::remove(candidatePath.c_str());
        if (!restart || restartQt(&error)) {
            const std::string version = data.get("version").str("manual");
            versions_.setConfigVersion(version);
            result(proto::kCmdAck, id, true, version, proto::kErrOk, "");
        } else {
            if (fileExists(backup)) (void)atomicReplace(backup, cfg_.configPath, nullptr);
            (void)restartQt(nullptr);
            result(proto::kCmdAck, id, false, versions_.configVersion(),
                   proto::kErrVersionCheck, "startup verification failed, rolled back: " + error);
        }
    }

    bool parseItems(const Json& data, std::vector<FileItem>* items,
                    std::string* err) {
        const Json list = data.get("items");
        if (!list.isArray() || list.size() == 0) {
            if (err) *err = "data.items must be a non-empty array";
            return false;
        }
        for (size_t i = 0; i < list.size(); ++i) {
            const Json item = list.at(i);
            FileItem f;
            f.id = item.get("id").str();
            f.url = item.get("url").str();
            f.md5 = item.get("md5").str();
            f.size = item.get("size").integer(0);
            f.local = item.get("local").str();
            if (!resolveTarget(item.get("path").str(), &f.path, err)) return false;
            if (f.url.empty() && f.local.empty()) {
                if (err) *err = "item requires url or local";
                return false;
            }
            if (f.url.empty()) f.local = normalizePath(f.local);
            items->push_back(std::move(f));
        }
        return true;
    }

    void applyItems(const std::string& progressType, const std::string& resultType,
                    const std::string& id, const std::string& version,
                    std::vector<FileItem>& items) {
        std::string error;
        if (!ensureDir(cfg_.paths.downloadRoot, &error)) {
            result(resultType, id, false, version, proto::kErrWrite, error);
            return;
        }
        for (size_t i = 0; i < items.size(); ++i) {
            FileItem& item = items[i];
            if (item.url.empty()) continue;
            item.local = joinPath(cfg_.paths.downloadRoot,
                                  std::to_string(proto::nowMs()) + "_" +
                                  std::to_string(i) + "_" + baseName(item.path));
            http::DownloadOptions opt;
            opt.timeoutS = 600;
            opt.allowedHosts = cfg_.allowedHosts;
            opt.cancel = &cancel_;
            opt.progress = [&](int64_t got, int64_t total) {
                const double pct = total > 0 ? 100.0 * static_cast<double>(got) /
                                                   static_cast<double>(total) : 0.0;
                const double scaled = (static_cast<double>(i) + pct / 100.0) *
                                      100.0 / static_cast<double>(items.size());
                this->progress(progressType, "download", scaled, got);
            };
            if (!http::download(item.url, item.local, item.md5, item.size, opt, &error)) {
                result(resultType, id, false, version,
                       error.find("md5") != std::string::npos ? proto::kErrMd5 : proto::kErrTimeout,
                       error);
                return;
            }
        }
        progress(progressType, "verify", 100.0, 0);

        Transaction tx;
        if (!tx.begin(cfg_, resultType)) {
            result(resultType, id, false, version, proto::kErrWrite, tx.error());
            return;
        }
        for (const auto& item : items) {
            if (!tx.add(item.path)) {
                tx.rollback();
                result(resultType, id, false, version, proto::kErrWrite, tx.error());
                return;
            }
        }
        progress(progressType, "flash", 100.0, 0);
        if (cfg_.manageQt) proc_.stop();
        for (const auto& item : items) {
            if (!atomicReplace(item.local, item.path, &error)) {
                tx.rollback();
                (void)restartQt(nullptr);
                result(resultType, id, false, version, proto::kErrWrite, error);
                return;
            }
        }
        if (!restartQt(&error)) {
            tx.rollback();
            (void)restartQt(nullptr);
            result(resultType, id, false, version, proto::kErrVersionCheck,
                   "startup verification failed, rolled back: " + error);
            return;
        }
        for (const auto& item : items) {
            if (!item.id.empty()) {
                std::string digest;
                (void)md5File(item.path, &digest, nullptr);
                versions_.setModel(item.id, version, digest);
            }
        }
        if (!version.empty()) {
            versions_.setSysVersion(version);
            versions_.setAppVersion(version);
        }
        tx.finish();
        progress(progressType, "reboot", 100.0, 0);
        result(resultType, id, true, version, proto::kErrOk, "");
    }

    void modelUpdate(const std::string& id, const Json& data) {
        std::vector<FileItem> items;
        std::string error;
        if (!parseItems(data, &items, &error)) {
            ack(proto::kModelAck, id, false, error);
            return;
        }
        ack(proto::kModelAck, id, true, "ready to download");
        applyItems(proto::kModelProgress, proto::kModelResult, id,
                   data.get("version").str(), items);
    }

    void ota(const std::string& id, const Json& data) {
        const std::string version = data.get("new_version").str();
        std::string error;
        double diskTotal = 0, diskUsed = 0;
        SysInfo info;
        info.disk(&diskTotal, &diskUsed);
        const double freeGb = diskTotal - diskUsed;
        const double needGb = static_cast<double>(data.get("file_size").integer(0)) /
                             (1024.0 * 1024.0 * 1024.0);
        if (freeGb > 0 && needGb > 0 && freeGb < needGb * 2.0 + 0.2) {
            ack(proto::kOtaAck, id, false, "disk space insufficient");
            return;
        }
        std::vector<FileItem> items;
        if (data.get("items").isArray()) {
            if (!parseItems(data, &items, &error)) {
                ack(proto::kOtaAck, id, false, error);
                return;
            }
        } else {
            const std::string url = data.get("download_url").str();
            if (url.empty()) {
                ack(proto::kOtaAck, id, false, "download_url or items is required");
                return;
            }
            const std::string package = data.get("package").str();
            if (package == "tar.gz") {
                const std::string archive = joinPath(cfg_.paths.downloadRoot, "firmware.tar.gz");
                if (!ensureDir(cfg_.paths.downloadRoot, &error)) {
                    ack(proto::kOtaAck, id, false, error);
                    return;
                }
                http::DownloadOptions opt;
                opt.allowedHosts = cfg_.allowedHosts;
                opt.cancel = &cancel_;
                opt.progress = [&](int64_t got, int64_t total) {
                    const double pct = total > 0 ? 100.0 * static_cast<double>(got) /
                                                       static_cast<double>(total) : 0.0;
                    this->progress(proto::kOtaProgress, "download", pct, got);
                };
                if (!http::download(url, archive, data.get("file_md5").str(),
                                    data.get("file_size").integer(0), opt, &error)) {
                    ack(proto::kOtaAck, id, false, "download failed: " + error);
                    return;
                }
                const std::string extractDir = joinPath(cfg_.paths.downloadRoot,
                                                       "extract_" + std::to_string(proto::nowMs()));
                if (!ensureDir(extractDir, &error) ||
                    !runCommand({"tar", "-xzf", archive, "-C", extractDir}, 120, &error)) {
                    ack(proto::kOtaAck, id, false, "extract failed: " + error);
                    return;
                }
                std::vector<std::string> relatives;
                collectFiles(extractDir, "", &relatives);
                if (relatives.empty()) {
                    ack(proto::kOtaAck, id, false, "package contains no files");
                    return;
                }
                for (const auto& rel : relatives) {
                    FileItem f;
                    f.local = joinPath(extractDir, rel);
                    std::string target;
                    if (!resolveTarget(rel, &target, &error)) {
                        ack(proto::kOtaAck, id, false, error);
                        return;
                    }
                    f.path = target;
                    items.push_back(std::move(f));
                }
            } else {
                FileItem f;
                f.url = url;
                f.md5 = data.get("file_md5").str();
                f.size = data.get("file_size").integer(0);
                const std::string raw = data.get("target_path").str();
                if (raw.empty() || !resolveTarget(raw, &f.path, &error)) {
                    ack(proto::kOtaAck, id, false,
                        raw.empty() ? "target_path is required" : error);
                    return;
                }
                items.push_back(std::move(f));
            }
        }
        ack(proto::kOtaAck, id, true, "ready to download");
        applyItems(proto::kOtaProgress, proto::kOtaResult, id, version, items);
    }

    void appRestart(const std::string& id, const Json& data) {
        (void)data;
        std::string error;
        const bool ok = restartQt(&error);
        Json out = Json::object();
        out.set("accept", Json(ok));
        out.set("reason", Json(ok ? std::string("restarted") : error));
        send(proto::envelope(proto::kCmdAck, cfg_.deviceId, out, id));
    }

    const Config& cfg_;
    VersionStore& versions_;
    ProcessManager& proc_;
    Sender sender_;
    std::atomic<bool> busy_{false};
    std::atomic<bool> cancel_{false};
};

} // namespace device
} // namespace wd
