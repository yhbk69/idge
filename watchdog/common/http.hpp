#pragma once
// Minimal HTTP download client for firmware/model packages.
// http:// is implemented in-tree (Content-Length responses, up to 5 redirects).
// https:// is delegated to curl because TLS cannot be implemented dependency-free;
// the URL is strictly validated before it is passed to a shell command.
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

#include "net.hpp"
#include "util.hpp"
#include "ws.hpp"

namespace wd {
namespace http {

struct DownloadOptions {
    int timeoutS = 600;
    std::vector<std::string> allowedHosts;
    std::function<void(int64_t, int64_t)> progress;
    std::atomic<bool>* cancel = nullptr;
};

inline bool hostAllowed(const std::string& host,
                        const std::vector<std::string>& allowed) {
    if (allowed.empty()) return true;
    const std::string h = toLower(host);
    for (const auto& entry : allowed)
        if (toLower(entry) == h) return true;
    return false;
}

inline bool shellSafe(const std::string& s) {
    // Deliberately strict: no '$', quotes, backticks, semicolons, pipes or
    // parentheses, so the URL cannot trigger expansion/command substitution
    // even when embedded in a double-quoted shell argument.
    for (unsigned char c : s) {
        if (std::isalnum(c)) continue;
        switch (c) {
        case '-': case '_': case '.': case '~': case ':': case '/':
        case '?': case '=': case '%': case '+': case ',': case '@':
        case '#': case '[': case ']':
            continue;
        default:
            return false;
        }
    }
    return true;
}

inline bool curlFetch(const std::string& url, const std::string& dest,
                      int timeoutS, std::string* err) {
    if (!shellSafe(url) || !shellSafe(dest)) {
        if (err) *err = "URL or destination contains unsafe shell characters";
        return false;
    }
    const std::string cmd = "curl -fSL --max-time " + std::to_string(timeoutS) +
                            " -o \"" + dest + "\" \"" + url + "\" >/dev/null 2>&1";
    const int rc = std::system(cmd.c_str());
    if (rc != 0) {
        if (err) *err = "curl failed for " + url + " (exit " + std::to_string(rc) + ")";
        return false;
    }
    return true;
}

inline int headerStatus(const std::string& head) {
    const size_t first = head.find(' ');
    if (first == std::string::npos) return 0;
    return std::atoi(head.c_str() + first + 1);
}

inline bool fetchOnce(const std::string& url, const std::string& dest,
                      const DownloadOptions& opt, std::string* err,
                      std::string* redirectUrl) {
    Url u;
    if (!parseUrl(url, &u, err)) return false;
    if (!hostAllowed(u.host, opt.allowedHosts)) {
        if (err) *err = "download host is not in the whitelist: " + u.host;
        return false;
    }
    if (u.scheme == "https") return curlFetch(url, dest, opt.timeoutS, err);
    if (u.scheme != "http") {
        if (err) *err = "unsupported download scheme: " + u.scheme;
        return false;
    }

    net::Socket fd = net::kInvalidSocket;
    if (!net::connectTo(u.host, u.port, 5000, &fd, err)) return false;

    const std::string request =
        "GET " + u.path + " HTTP/1.1\r\n" +
        "Host: " + u.host + "\r\n" +
        "User-Agent: idge-watchdog/1.0\r\n" +
        "Accept: */*\r\n" +
        "Connection: close\r\n\r\n";
    if (!net::sendAll(fd, request, err)) { net::closeSocket(fd); return false; }

    std::string head, remainder;
    std::string localErr;
    if (!ws::readHttpHead(fd, &head, &remainder, &localErr, 30000)) {
        if (err) *err = "HTTP header read failed: " + localErr;
        net::closeSocket(fd);
        return false;
    }
    const int status = headerStatus(head);
    std::string location;
    ws::headerValue(head, "Location", &location);
    if (status >= 300 && status < 400 && !location.empty()) {
        net::closeSocket(fd);
        *redirectUrl = startsWith(toLower(location), "http://") ||
                       startsWith(toLower(location), "https://")
                       ? location
                       : u.scheme + "://" + u.host + (location.empty() || location[0] == '/' ? "" : "/") + location;
        return true;
    }
    if (status != 200) {
        if (err) *err = "HTTP " + std::to_string(status) + " for " + url;
        net::closeSocket(fd);
        return false;
    }
    std::string transfer;
    ws::headerValue(head, "Transfer-Encoding", &transfer);
    if (toLower(transfer).find("chunked") != std::string::npos) {
        if (err) *err = "chunked HTTP responses are unsupported; serve the file with Content-Length";
        net::closeSocket(fd);
        return false;
    }
    std::string lengthText;
    ws::headerValue(head, "Content-Length", &lengthText);
    const bool haveLength = !trim(lengthText).empty();
    const int64_t total = haveLength ? std::atoll(trim(lengthText).c_str()) : -1;

    const std::string dir = dirName(dest);
    if (!dir.empty() && !ensureDir(dir, err)) { net::closeSocket(fd); return false; }
    FILE* out = std::fopen(dest.c_str(), "wb");
    if (!out) {
        if (err) *err = "cannot create download file " + dest;
        net::closeSocket(fd);
        return false;
    }

    bool ok = true;
    int64_t received = 0;
    int64_t lastReport = 0;
    const auto report = [&](bool force) {
        if (!opt.progress) return;
        if (!force && received - lastReport < 256 * 1024) return;
        lastReport = received;
        opt.progress(received, total);
    };
    const auto append = [&](const char* p, size_t n) {
        if (n == 0) return;
        if (std::fwrite(p, 1, n, out) != n) ok = false;
        else received += static_cast<int64_t>(n);
    };
    append(remainder.data(), remainder.size());
    report(false);

    const int timeoutSeconds = opt.timeoutS > 0 ? opt.timeoutS : 600;
    const int64_t deadline = steadyMs() + static_cast<int64_t>(timeoutSeconds) * 1000;
    char buf[8192];
    while (ok && (total < 0 || received < total)) {
        if (steadyMs() > deadline) {
            if (err) *err = "download timeout";
            ok = false;
            break;
        }
        if (opt.cancel && opt.cancel->load()) {
            if (err) *err = "download cancelled";
            ok = false;
            break;
        }
        int got = 0;
        const net::RecvStatus st = net::recvSome(fd, buf, static_cast<int>(sizeof(buf)), &got, &localErr);
        if (st == net::RecvStatus::Ok) {
            append(buf, static_cast<size_t>(got));
            report(false);
        } else if (st == net::RecvStatus::Timeout) {
            continue;
        } else if (st == net::RecvStatus::Closed) {
            break;
        } else {
            if (err) *err = "download socket error: " + localErr;
            ok = false;
        }
    }
    report(true);
    std::fflush(out);
    std::fclose(out);
    net::closeSocket(fd);

    if (ok && haveLength && received != total) {
        if (err) *err = "incomplete download: got " + std::to_string(received) +
                        " of " + std::to_string(total);
        ok = false;
    }
    if (!ok) std::remove(dest.c_str());
    return ok;
}

inline bool download(const std::string& url, const std::string& dest,
                     const std::string& expectedMd5, int64_t expectedSize,
                     const DownloadOptions& opt, std::string* err) {
    std::string current = url;
    for (int hop = 0; hop < 5; ++hop) {
        std::string redirect;
        if (!fetchOnce(current, dest, opt, err, &redirect)) return false;
        if (redirect.empty()) break;
        current = redirect;
        if (hop == 4) {
            if (err) *err = "too many redirects";
            return false;
        }
    }
    if (expectedSize > 0) {
        const int64_t actual = fileSize(dest);
        if (actual != expectedSize) {
            if (err) *err = "size mismatch: got " + std::to_string(actual) +
                            ", expected " + std::to_string(expectedSize);
            std::remove(dest.c_str());
            return false;
        }
    }
    if (!expectedMd5.empty()) {
        std::string actual;
        if (!md5File(dest, &actual, err)) { std::remove(dest.c_str()); return false; }
        if (toLower(actual) != toLower(expectedMd5)) {
            if (err) *err = "md5 mismatch: got " + actual + ", expected " + expectedMd5;
            std::remove(dest.c_str());
            return false;
        }
    }
    return true;
}

} // namespace http
} // namespace wd
