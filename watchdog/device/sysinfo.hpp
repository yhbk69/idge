#pragma once
// Linux system metrics. Reads /proc, statvfs and the RKNN debugfs node.
// The Qt process is never queried: app state comes from the process manager.
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include <sys/statvfs.h>

#include "../common/json.hpp"
#include "../common/util.hpp"
#include "config.hpp"

namespace wd {
namespace device {

class SysInfo {
public:
    double cpuUsage() {
        std::string text;
        if (!readFile("/proc/stat", &text, nullptr)) return 0.0;
        const size_t end = text.find('\n');
        const std::string line = end == std::string::npos ? text : text.substr(0, end);
        const auto parts = split(line, ' ');
        uint64_t total = 0, idle = 0;
        int index = 0;
        for (const auto& p : parts) {
            if (p.empty()) continue;
            if (index == 0) { ++index; continue; } // "cpu"
            const uint64_t v = std::strtoull(p.c_str(), nullptr, 10);
            if (index == 4 || index == 5) idle += v; // idle, iowait
            total += v;
            ++index;
            if (index > 8) break;
        }
        if (total == 0) return 0.0;
        if (first_) {
            first_ = false;
            lastTotal_ = total; lastIdle_ = idle;
            return 0.0;
        }
        const uint64_t dt = total > lastTotal_ ? total - lastTotal_ : 0;
        const uint64_t di = idle > lastIdle_ ? idle - lastIdle_ : 0;
        lastTotal_ = total; lastIdle_ = idle;
        if (dt == 0) return 0.0;
        double usage = 100.0 * static_cast<double>(dt - di) / static_cast<double>(dt);
        if (usage < 0.0) usage = 0.0;
        if (usage > 100.0) usage = 100.0;
        return usage;
    }

    void memory(double* totalMb, double* usedMb) {
        std::string text;
        *totalMb = 0.0; *usedMb = 0.0;
        if (!readFile("/proc/meminfo", &text, nullptr)) return;
        double totalKb = 0.0, availKb = 0.0;
        for (const auto& line : split(text, '\n')) {
            if (startsWith(line, "MemTotal:")) totalKb = numberAfter(line);
            else if (startsWith(line, "MemAvailable:")) availKb = numberAfter(line);
        }
        *totalMb = totalKb / 1024.0;
        *usedMb = (totalKb > availKb ? totalKb - availKb : 0.0) / 1024.0;
    }

    void disk(double* totalGb, double* usedGb) {
        *totalGb = 0.0; *usedGb = 0.0;
        struct statvfs st{};
        if (::statvfs("/", &st) != 0) return;
        const double unit = 1024.0 * 1024.0 * 1024.0;
        const double block = static_cast<double>(st.f_frsize);
        *totalGb = static_cast<double>(st.f_blocks) * block / unit;
        const uint64_t freeBlocks = st.f_bfree;
        *usedGb = static_cast<double>(st.f_blocks - freeBlocks) * block / unit;
    }

    double npuUsage(bool* available) {
        *available = false;
        const std::vector<std::string> candidates = {
            "/sys/kernel/debug/rknpu/load",
            "/sys/kernel/debug/rknpu/load0",
            "/sys/class/devfreq/fdab0000.npu/load"
        };
        for (const auto& path : candidates) {
            std::string text;
            if (!readFile(path, &text, nullptr) || text.empty()) continue;
            double sum = 0.0;
            int count = 0;
            size_t i = 0;
            while (i < text.size()) {
                if (std::isdigit(static_cast<unsigned char>(text[i]))) {
                    size_t j = i;
                    while (j < text.size() &&
                           std::isdigit(static_cast<unsigned char>(text[j]))) ++j;
                    if (j < text.size() && text[j] == '%') {
                        sum += std::strtod(text.substr(i, j - i).c_str(), nullptr);
                        ++count;
                    }
                    i = j;
                } else {
                    ++i;
                }
            }
            if (count > 0) {
                *available = true;
                return sum / count;
            }
        }
        return 0.0;
    }

    int64_t uptimeS() {
        std::string text;
        if (!readFile("/proc/uptime", &text, nullptr)) return 0;
        return static_cast<int64_t>(std::strtod(text.c_str(), nullptr));
    }

    Json collect(const Config& cfg, const VersionStore& versions,
                 bool appRunning, int64_t appUptimeS, int restartCount) {
        (void)cfg;
        double memTotal = 0, memUsed = 0, diskTotal = 0, diskUsed = 0;
        bool npuOk = false;
        const double cpu = cpuUsage();
        memory(&memTotal, &memUsed);
        disk(&diskTotal, &diskUsed);
        const double npu = npuUsage(&npuOk);

        Json data = Json::object();
        data.set("cpu_usage", Json(cpu));
        data.set("mem_total_mb", Json(memTotal));
        data.set("mem_used_mb", Json(memUsed));
        data.set("disk_total_gb", Json(diskTotal));
        data.set("disk_used_gb", Json(diskUsed));
        data.set("npu_usage", Json(npu));
        data.set("npu_available", Json(npuOk));
        data.set("sys_version", Json(versions.sysVersion()));
        data.set("app_version", Json(versions.appVersion()));
        data.set("config_version", Json(versions.configVersion()));
        data.set("uptime_s", Json(uptimeS()));
        data.set("app_uptime_s", Json(appUptimeS));
        data.set("app_running", Json(appRunning));
        data.set("app_restart_count", Json(restartCount));
        data.set("models", versions.models());
        data.set("online", Json(true));
        return data;
    }

private:
    static double numberAfter(const std::string& line) {
        const size_t colon = line.find(':');
        if (colon == std::string::npos) return 0.0;
        return std::strtod(line.c_str() + colon + 1, nullptr);
    }
    bool first_ = true;
    uint64_t lastTotal_ = 0;
    uint64_t lastIdle_ = 0;
};

} // namespace device
} // namespace wd
