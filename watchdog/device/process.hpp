#pragma once
// Qt application lifecycle: fork/execve in its own process group so that
// face_recognition / rknn_yolo11_demo / PPOCR children are stopped together.
// All public methods are safe to call from the heartbeat and update threads.
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../common/util.hpp"
#include "config.hpp"

extern "C" { extern char** environ; }

namespace wd {
namespace device {

class ProcessManager {
public:
    explicit ProcessManager(const Config& cfg) : cfg_(cfg) {}

    void start();
    void stop();
    bool running();
    void tick(bool allowRestart);

    bool alive() const { return alive_.load(); }
    int restarts() const { return restarts_.load(); }
    int64_t startedAtMs() const { return startedAtMs_.load(); }
    bool everStarted() const { return everStarted_.load(); }

private:
    void spawnLocked();
    void stopLocked();
    bool runningLocked();
    void onExitedLocked() {
        int index = backoffIdx_;
        if (index >= static_cast<int>(cfg_.qt.restartBackoffS.size()))
            index = static_cast<int>(cfg_.qt.restartBackoffS.size()) - 1;
        const int seconds = index >= 0 ? cfg_.qt.restartBackoffS[static_cast<size_t>(index)] : 5;
        nextStartMs_ = steadyMs() + static_cast<int64_t>(seconds) * 1000;
        ++backoffIdx_;
        restarts_.fetch_add(1);
        logError("Qt app exited; next start in " + std::to_string(seconds) + "s");
    }

    const Config& cfg_;
    mutable std::mutex mtx_;
    std::atomic<bool> alive_{false};
    std::atomic<bool> everStarted_{false};
    std::atomic<int> restarts_{0};
    std::atomic<int64_t> startedAtMs_{0};
    pid_t pid_ = -1;
    int backoffIdx_ = 0;
    int64_t nextStartMs_ = 0;
};

inline void ProcessManager::spawnLocked() {
    std::vector<std::string> args;
    args.push_back(cfg_.qt.command);
    for (const auto& a : cfg_.qt.args) args.push_back(a);
    std::vector<char*> argv;
    for (auto& s : args) argv.push_back(const_cast<char*>(s.c_str()));
    argv.push_back(nullptr);

    // Never inject QT_XCB_GL_INTEGRATION: main.cpp picks the GL integration
    // itself from the desktop session. We only pass through + explicit values.
    std::map<std::string, std::string> env;
    if (cfg_.qt.inheritEnv && environ) {
        for (char** e = environ; *e; ++e) {
            const std::string item(*e);
            const size_t eq = item.find('=');
            if (eq != std::string::npos) env[item.substr(0, eq)] = item.substr(eq + 1);
        }
    }
    for (const auto& key : cfg_.qt.unsetEnv) env.erase(key);
    for (const auto& kv : cfg_.qt.env) env[kv.first] = kv.second;

    std::vector<std::string> envStrings;
    for (const auto& kv : env) envStrings.push_back(kv.first + "=" + kv.second);
    std::vector<char*> envp;
    for (auto& s : envStrings) envp.push_back(const_cast<char*>(s.c_str()));
    envp.push_back(nullptr);

    const pid_t p = ::fork();
    if (p < 0) {
        logError("fork failed: " + std::string(std::strerror(errno)));
        nextStartMs_ = steadyMs() + 5000;
        return;
    }
    if (p == 0) {
        // Child after fork in a multithreaded process: only async-signal-safe calls.
        // Failure to change directory / drop privileges must abort the launch, not
        // silently exec Qt in the wrong cwd or as root.
        (void)::setpgid(0, 0);
        auto childFail = [](const char* what) -> void {
            const ssize_t w1 = ::write(STDERR_FILENO, what, std::strlen(what));
            const ssize_t w2 = ::write(STDERR_FILENO, "\n", 1);
            (void)w1; (void)w2;
            _exit(127);
        };
        if (!cfg_.qt.workDir.empty() && ::chdir(cfg_.qt.workDir.c_str()) != 0)
            childFail("watchdog: chdir to qt.workDir failed");
        if (cfg_.qt.gid >= 0 && ::setgid(static_cast<gid_t>(cfg_.qt.gid)) != 0)
            childFail("watchdog: setgid failed");
        if (cfg_.qt.uid >= 0 && ::setuid(static_cast<uid_t>(cfg_.qt.uid)) != 0)
            childFail("watchdog: setuid failed");
        ::execve(cfg_.qt.command.c_str(), argv.data(), envp.data());
        childFail("watchdog: execve failed");
    }
    (void)::setpgid(p, p); // race-free even if the child already called setpgid
    pid_ = p;
    startedAtMs_.store(steadyMs());
    everStarted_.store(true);
    alive_.store(true);
    logInfo("Qt app started pid=" + std::to_string(static_cast<long long>(p)));
}

inline void ProcessManager::stopLocked() {
    if (pid_ <= 0) { alive_.store(false); return; }
    const pid_t p = pid_;
    if (::kill(-p, SIGTERM) != 0) (void)::kill(p, SIGTERM);
    const int loops = cfg_.qt.gracefulStopS > 0 ? cfg_.qt.gracefulStopS * 10 : 10;
    for (int i = 0; i < loops; ++i) {
        int status = 0;
        const pid_t r = ::waitpid(p, &status, WNOHANG);
        if (r == p || (r < 0 && errno == ECHILD)) {
            pid_ = -1;
            alive_.store(false);
            logInfo("Qt app stopped gracefully");
            return;
        }
        sleepMs(100);
    }
    logWarn("Qt app did not stop in time; killing process group");
    (void)::kill(-p, SIGKILL);
    (void)::kill(p, SIGKILL);
    int status = 0;
    (void)::waitpid(p, &status, 0);
    pid_ = -1;
    alive_.store(false);
}

inline bool ProcessManager::runningLocked() {
    if (pid_ <= 0) { alive_.store(false); return false; }
    int status = 0;
    const pid_t r = ::waitpid(pid_, &status, WNOHANG);
    if (r == pid_ || (r < 0 && errno == ECHILD) || ::kill(pid_, 0) != 0) {
        pid_ = -1;
        alive_.store(false);
        onExitedLocked();
        return false;
    }
    alive_.store(true);
    return true;
}

inline void ProcessManager::start() {
    std::lock_guard<std::mutex> lk(mtx_);
    spawnLocked();
}
inline void ProcessManager::stop() {
    std::lock_guard<std::mutex> lk(mtx_);
    stopLocked();
}
inline bool ProcessManager::running() {
    std::lock_guard<std::mutex> lk(mtx_);
    return runningLocked();
}

inline void ProcessManager::tick(bool allowRestart) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!cfg_.manageQt || !allowRestart) return;
    if (pid_ > 0) {
        if (runningLocked() && startedAtMs_.load() > 0 &&
            steadyMs() - startedAtMs_.load() > 60000)
            backoffIdx_ = 0;
        return;
    }
    if (!allowRestart) return;
    if (steadyMs() < nextStartMs_) return;
    spawnLocked();
}

} // namespace device
} // namespace wd
