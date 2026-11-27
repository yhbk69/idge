// idge-watchdog: standalone device agent. Builds only on Linux.
//   ./idge-watchdog --config /opt/idge-watchdog/config/watchdog.json
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "../common/net.hpp"
#include "../common/util.hpp"
#include "watchdog.hpp"

namespace {
volatile std::sig_atomic_t g_stop = 0;
void onSignal(int) { g_stop = 1; }

std::string locateConfig(int argc, char** argv) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--config") == 0 || std::strcmp(argv[i], "-c") == 0)
            return std::string(argv[i + 1]);
    }
    const char* fromEnv = std::getenv("IDGE_WATCHDOG_CONFIG");
    if (fromEnv && *fromEnv) return std::string(fromEnv);
    const char* candidates[] = {
        "./watchdog.json",
        "/etc/idge-watchdog/watchdog.json",
        "/opt/idge-watchdog/config/watchdog.json",
        nullptr
    };
    for (int i = 0; candidates[i]; ++i)
        if (wd::fileExists(candidates[i])) return std::string(candidates[i]);
    return std::string();
}
} // namespace

int main(int argc, char** argv) {
    std::string error;
    if (!wd::net::init(&error)) {
        wd::logError("network init failed: " + error);
        return 1;
    }
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    const std::string configPath = locateConfig(argc, argv);
    if (configPath.empty()) {
        wd::logError("no watchdog config found; use --config <path> or set IDGE_WATCHDOG_CONFIG");
        return 1;
    }

    wd::device::Watchdog watchdog;
    if (!watchdog.init(configPath, &error)) {
        wd::logError("init failed: " + (error.empty() ? std::string("unknown") : error));
        return 1;
    }

    std::atomic<bool> done{false};
    std::thread stopper([&]() {
        while (g_stop == 0 && !done.load()) wd::sleepMs(200);
        if (g_stop != 0) watchdog.requestStop();
    });

    const int rc = watchdog.run();
    done.store(true);
    if (stopper.joinable()) stopper.join();
    wd::logInfo("watchdog exited");
    return rc;
}
