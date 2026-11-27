#pragma once
// Logging, safe file writes, version manifest, config redaction, URL helpers.
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "hash.hpp"
#include "json.hpp"
#include "proto.hpp"

namespace wd {

inline int64_t steadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

inline void sleepMs(int ms) {
    if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

// ---------------------------------------------------------------------------
// Logging: stderr plus an optional append-only file.
// ---------------------------------------------------------------------------
inline std::string& logFilePath() { static std::string p; return p; }
inline std::mutex& logMutex() { static std::mutex m; return m; }

inline void setLogFile(const std::string& path) {
    std::lock_guard<std::mutex> lk(logMutex());
    logFilePath() = path;
}

inline void logLine(const char* level, const std::string& text) {
    std::lock_guard<std::mutex> lk(logMutex());
    const std::string line = "[" + std::to_string(proto::nowMs()) + "] [" +
                             level + "] " + text + "\n";
    std::fputs(line.c_str(), stderr);
    std::fflush(stderr);
    if (!logFilePath().empty()) {
        FILE* f = std::fopen(logFilePath().c_str(), "ab");
        if (f) {
            std::fwrite(line.data(), 1, line.size(), f);
            std::fclose(f);
        }
    }
}
inline void logInfo(const std::string& s)  { logLine("INFO", s); }
inline void logWarn(const std::string& s)  { logLine("WARN", s); }
inline void logError(const std::string& s) { logLine("ERROR", s); }

// ---------------------------------------------------------------------------
// String helpers.
// ---------------------------------------------------------------------------
inline std::string toLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
inline std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}
inline std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        const size_t pos = s.find(sep, start);
        if (pos == std::string::npos) { out.push_back(s.substr(start)); break; }
        out.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return out;
}
inline bool startsWith(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}
inline bool endsWith(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// ---------------------------------------------------------------------------
// Paths. Deliberately avoids std::filesystem so GCC < 9 does not need -lstdc++fs.
// ---------------------------------------------------------------------------
inline std::string joinPath(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    if (a.back() == '/' || a.back() == '\\') return a + b;
    return a + "/" + b;
}
inline std::string normalizePath(const std::string& in) {
    std::string s;
    for (char c : in) s.push_back(c == '\\' ? '/' : c);
    const bool absolute = !s.empty() && s[0] == '/';
    const auto parts = split(s, '/');
    std::vector<std::string> stack;
    for (const auto& p : parts) {
        if (p.empty() || p == ".") continue;
        if (p == "..") {
            if (!stack.empty() && stack.back() != "..") stack.pop_back();
            else if (!absolute) stack.push_back("..");
        } else {
            stack.push_back(p);
        }
    }
    std::string out = absolute ? "/" : "";
    for (size_t i = 0; i < stack.size(); ++i) {
        if (i) out += "/";
        out += stack[i];
    }
    return out;
}
inline std::string baseName(const std::string& path) {
    const std::string norm = normalizePath(path);
    const size_t pos = norm.find_last_of('/');
    return pos == std::string::npos ? norm : norm.substr(pos + 1);
}
inline std::string dirName(const std::string& path) {
    const std::string norm = normalizePath(path);
    const size_t pos = norm.find_last_of('/');
    if (pos == std::string::npos) return "";
    return pos == 0 ? std::string("/") : norm.substr(0, pos);
}
inline bool isUnder(const std::string& path, const std::string& root) {
    const std::string p = normalizePath(path);
    std::string r = normalizePath(root);
    while (r.size() > 1 && r.back() == '/') r.pop_back();
    return p.size() > r.size() && p.compare(0, r.size(), r) == 0 && p[r.size()] == '/';
}
inline bool makeOneDir(const std::string& p) {
#ifdef _WIN32
    return ::_mkdir(p.c_str()) == 0 || errno == EEXIST;
#else
    return ::mkdir(p.c_str(), 0755) == 0 || errno == EEXIST;
#endif
}
inline bool ensureDir(const std::string& path, std::string* err) {
    const std::string norm = normalizePath(path);
    std::string cur = (!norm.empty() && norm[0] == '/') ? "/" : "";
    for (const auto& part : split(norm, '/')) {
        if (part.empty() || part == ".") continue;
        if (part.size() == 2 && part[1] == ':') { cur += part; continue; } // Windows drive
        cur = joinPath(cur, part);
        if (!makeOneDir(cur)) {
            if (err) *err = "cannot create directory " + cur + ": " + std::strerror(errno);
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// File IO with atomic replace and backup.
// ---------------------------------------------------------------------------
inline bool fileExists(const std::string& path) {
#ifdef _WIN32
    struct _stat st{};
    return ::_stat(path.c_str(), &st) == 0;
#else
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0;
#endif
}
inline int64_t fileSize(const std::string& path) {
#ifdef _WIN32
    struct _stat st{};
    if (::_stat(path.c_str(), &st) != 0) return -1;
#else
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) return -1;
#endif
    return static_cast<int64_t>(st.st_size);
}
inline bool readFile(const std::string& path, std::string* out, std::string* err) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        if (err) *err = "cannot open " + path + ": " + std::strerror(errno);
        return false;
    }
    out->clear();
    char buf[8192];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out->append(buf, n);
    const bool ok = std::ferror(f) == 0;
    std::fclose(f);
    if (!ok && err) *err = "read error on " + path;
    return ok;
}
inline bool copyFile(const std::string& src, const std::string& dst, std::string* err) {
    FILE* in = std::fopen(src.c_str(), "rb");
    if (!in) {
        if (err) *err = "cannot open source " + src;
        return false;
    }
    FILE* out = std::fopen(dst.c_str(), "wb");
    if (!out) {
        std::fclose(in);
        if (err) *err = "cannot open destination " + dst;
        return false;
    }
    char buf[16384];
    size_t n = 0;
    bool ok = true;
    while ((n = std::fread(buf, 1, sizeof(buf), in)) > 0) {
        if (std::fwrite(buf, 1, n, out) != n) { ok = false; break; }
    }
    if (std::ferror(in)) ok = false;
    if (std::fflush(out) != 0) ok = false;
    std::fclose(in);
    std::fclose(out);
    if (!ok) {
        std::remove(dst.c_str());
        if (err) *err = "copy failed: " + src + " -> " + dst;
    }
    return ok;
}
inline void syncFile(FILE* f) {
    std::fflush(f);
#ifdef _WIN32
    ::_commit(::_fileno(f));
#else
    ::fsync(::fileno(f));
#endif
}
inline bool writeRawFile(const std::string& path, const std::string& content,
                         std::string* err) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        if (err) *err = "cannot create " + path;
        return false;
    }
    const bool ok = content.empty() ||
                    std::fwrite(content.data(), 1, content.size(), f) == content.size();
    syncFile(f);
    std::fclose(f);
    if (!ok) {
        std::remove(path.c_str());
        if (err) *err = "write failed: " + path;
    }
    return ok;
}
inline bool renameReplace(const std::string& src, const std::string& dst,
                          std::string* err) {
#ifdef _WIN32
    std::remove(dst.c_str());
#endif
    if (std::rename(src.c_str(), dst.c_str()) == 0) return true;
    if (err) *err = "rename failed: " + src + " -> " + dst + ": " + std::strerror(errno);
    return false;
}
inline bool atomicWrite(const std::string& path, const std::string& content,
                        std::string* err) {
    const std::string tmp = path + ".tmp";
    if (!writeRawFile(tmp, content, err)) return false;
    if (!renameReplace(tmp, path, err)) {
        std::remove(tmp.c_str());
        return false;
    }
    return true;
}
inline bool atomicReplace(const std::string& sourceFile, const std::string& target,
                          std::string* err) {
    const std::string tmp = target + ".new";
    if (!copyFile(sourceFile, tmp, err)) return false;
    if (!renameReplace(tmp, target, err)) {
        std::remove(tmp.c_str());
        return false;
    }
    return true;
}
inline bool backupFile(const std::string& source, const std::string& backupDir,
                       size_t index, std::string* backupPath, std::string* err) {
    if (!ensureDir(backupDir, err)) return false;
    *backupPath = joinPath(backupDir, std::to_string(index) + "_" + baseName(source));
    if (!fileExists(source)) return true; // new file: nothing to back up
    return copyFile(source, *backupPath, err);
}
inline bool md5File(const std::string& path, std::string* hex, std::string* err) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        if (err) *err = "cannot open for md5: " + path;
        return false;
    }
    Md5 digest;
    char buf[16384];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
        digest.update(reinterpret_cast<const uint8_t*>(buf), n);
    const bool ok = std::ferror(f) == 0;
    std::fclose(f);
    if (!ok) {
        if (err) *err = "read error while hashing " + path;
        return false;
    }
    *hex = digest.hex();
    return true;
}

// ---------------------------------------------------------------------------
// Config redaction: never leak SIP passwords / tokens to the server console.
// ---------------------------------------------------------------------------
inline bool isSecretKey(const std::string& key) {
    const std::string k = toLower(key);
    return k.find("password") != std::string::npos ||
           k.find("token") != std::string::npos ||
           k.find("secret") != std::string::npos ||
           k.find("authorization") != std::string::npos ||
           k == "key" || k == "private_key";
}
// Merge a patch into a base object. Redaction placeholders ("***") are
// skipped so a cfg_report round-trip can never overwrite a real password.
inline Json mergeJson(Json base, const Json& patch) {
    if (!patch.isObject()) return patch.clone();
    if (!base.isObject()) base = Json::object();
    for (const auto& kv : patch.members()) {
        const Json& value = *kv.second;
        if (value.isString() && value.str() == "***") continue;
        if (value.isObject() && base.get(kv.first).isObject())
            base.set(kv.first, mergeJson(base.get(kv.first).clone(), value));
        else
            base.set(kv.first, value.clone());
    }
    return base;
}

inline Json redact(const Json& in) {
    if (in.isObject()) {
        Json out = Json::object();
        for (const auto& kv : in.members()) {
            if (isSecretKey(kv.first)) out.set(kv.first, Json(std::string("***")));
            else out.set(kv.first, redact(*kv.second));
        }
        return out;
    }
    if (in.isArray()) {
        Json out = Json::array();
        for (const auto& item : in.items()) out.push(redact(*item));
        return out;
    }
    return in;
}

// ---------------------------------------------------------------------------
// Version manifest (owned exclusively by the watchdog, invisible to Qt).
// ---------------------------------------------------------------------------
class VersionStore {
public:
    bool load(const std::string& path, std::string* err) {
        std::lock_guard<std::mutex> lk(mtx_);
        path_ = path;
        std::string text;
        if (!fileExists(path)) {
            root_ = defaultRoot();
            return saveLocked(err);
        }
        if (!readFile(path, &text, err)) return false;
        root_ = Json::parse(text, err);
        if (!root_.isObject()) {
            if (err && err->empty()) *err = "version file is not a JSON object";
            root_ = defaultRoot();
            return false;
        }
        return true;
    }
    std::string sysVersion() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return root_.get("sys_version").str("unknown");
    }
    std::string appVersion() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return root_.get("app_version").str("unknown");
    }
    std::string configVersion() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return root_.get("config_version").str("unknown");
    }
    Json models() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return root_.get("models").clone();
    }
    Json snapshot() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return root_.clone();
    }
    void setSysVersion(const std::string& v) { set("sys_version", Json(v)); }
    void setAppVersion(const std::string& v) { set("app_version", Json(v)); }
    void setConfigVersion(const std::string& v) { set("config_version", Json(v)); }
    void setModel(const std::string& id, const std::string& version,
                  const std::string& md5) {
        std::lock_guard<std::mutex> lk(mtx_);
        Json arr = root_.get("models");
        if (!arr.isArray()) arr = Json::array();
        Json result = Json::array();
        bool found = false;
        for (size_t i = 0; i < arr.size(); ++i) {
            Json item = arr.at(i);
            if (item.get("id").str() == id) {
                item.set("version", Json(version));
                item.set("md5", Json(md5));
                found = true;
            }
            result.push(std::move(item));
        }
        if (!found) {
            Json item = Json::object();
            item.set("id", Json(id));
            item.set("version", Json(version));
            item.set("md5", Json(md5));
            result.push(std::move(item));
        }
        root_.set("models", std::move(result));
        (void)saveLocked(nullptr);
    }
    bool save(std::string* err) {
        std::lock_guard<std::mutex> lk(mtx_);
        return saveLocked(err);
    }
private:
    void set(const std::string& key, Json value) {
        std::lock_guard<std::mutex> lk(mtx_);
        root_.set(key, std::move(value));
        (void)saveLocked(nullptr);
    }
    static Json defaultRoot() {
        Json r = Json::object();
        r.set("sys_version", Json(std::string("unknown")));
        r.set("app_version", Json(std::string("unknown")));
        r.set("config_version", Json(std::string("unknown")));
        r.set("models", Json::array());
        return r;
    }
    bool saveLocked(std::string* err) {
        if (path_.empty()) return true;
        const std::string dir = dirName(path_);
        if (!dir.empty() && !ensureDir(dir, err)) return false;
        return atomicWrite(path_, root_.pretty() + "\n", err);
    }
    mutable std::mutex mtx_;
    std::string path_;
    Json root_ = defaultRoot();
};

// ---------------------------------------------------------------------------
// URL parsing (ws/wss/http/https).
// ---------------------------------------------------------------------------
struct Url {
    std::string scheme;
    std::string host;
    std::string path;
    int port = 0;
};
inline bool parseUrl(const std::string& url, Url* out, std::string* err) {
    const size_t sep = url.find("://");
    if (sep == std::string::npos) {
        if (err) *err = "URL has no scheme: " + url;
        return false;
    }
    out->scheme = toLower(url.substr(0, sep));
    const std::string rest = url.substr(sep + 3);
    const size_t slash = rest.find('/');
    const std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
    out->path = slash == std::string::npos ? "/" : rest.substr(slash);
    const size_t colon = authority.rfind(':');
    if (colon != std::string::npos) {
        out->host = authority.substr(0, colon);
        out->port = std::atoi(authority.substr(colon + 1).c_str());
    } else {
        out->host = authority;
        if (out->scheme == "wss" || out->scheme == "https") out->port = 443;
        else if (out->scheme == "ws") out->port = 80;
        else if (out->scheme == "http") out->port = 80;
        else out->port = 0;
    }
    if (out->host.empty() || out->port <= 0) {
        if (err) *err = "invalid URL authority: " + url;
        return false;
    }
    return true;
}

} // namespace wd
