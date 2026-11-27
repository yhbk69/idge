// idge-ws-server: one port serves both device WebSockets and the browser console.
//   ./idge-ws-server --port 9000 --token change-me
//   ./idge-ws-server --config server.json
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "../common/json.hpp"
#include "../common/net.hpp"
#include "../common/util.hpp"
#include "server.hpp"

namespace {
volatile std::sig_atomic_t g_stop = 0;
void onSignal(int) { g_stop = 1; }

struct Options {
    int port = 9000;
    int offlineAfterS = 30;
    size_t historySize = 180;
    size_t logSize = 400;
    std::string token;
    std::string logFile;
};

bool loadConfig(const std::string& path, Options* out, std::string* err) {
    std::string text;
    if (!wd::readFile(path, &text, err)) return false;
    const wd::Json root = wd::Json::parse(text, err);
    if (!root.isObject()) {
        if (err && err->empty()) *err = "server config is not a JSON object";
        return false;
    }
    if (root.get("port").isNumber()) out->port = static_cast<int>(root.get("port").integer(9000));
    if (root.get("offline_after_s").isNumber())
        out->offlineAfterS = static_cast<int>(root.get("offline_after_s").integer(30));
    if (root.get("token").isString()) out->token = root.get("token").str();
    if (root.get("log_file").isString()) out->logFile = root.get("log_file").str();
    if (root.get("history_size").isNumber())
        out->historySize = static_cast<size_t>(root.get("history_size").integer(180));
    if (root.get("log_size").isNumber())
        out->logSize = static_cast<size_t>(root.get("log_size").integer(400));
    return true;
}
} // namespace

int main(int argc, char** argv) {
    Options opt;
    std::string configPath;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--config") == 0 && i + 1 < argc) configPath = argv[++i];
        else if (std::strcmp(argv[i], "--port") == 0 && i + 1 < argc) opt.port = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--token") == 0 && i + 1 < argc) opt.token = argv[++i];
        else if (std::strcmp(argv[i], "--offline-after") == 0 && i + 1 < argc)
            opt.offlineAfterS = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--log-file") == 0 && i + 1 < argc) opt.logFile = argv[++i];
    }
    if (!configPath.empty()) {
        const std::string savedToken = opt.token;
        std::string error;
        if (!loadConfig(configPath, &opt, &error)) {
            wd::logError("config error: " + (error.empty() ? std::string("unknown") : error));
            return 1;
        }
        if (!savedToken.empty()) opt.token = savedToken;
    }
    if (opt.port <= 0 || opt.port > 65535) opt.port = 9000;

    std::string error;
    if (!wd::net::init(&error)) {
        wd::logError("network init failed: " + error);
        return 1;
    }
    if (!opt.logFile.empty()) {
        (void)wd::ensureDir(wd::dirName(opt.logFile), nullptr);
        wd::setLogFile(opt.logFile);
    }
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    wd::server::WsServer::Options serverOpt;
    serverOpt.port = opt.port;
    serverOpt.token = opt.token;
    serverOpt.offlineAfterS = opt.offlineAfterS;
    serverOpt.historySize = opt.historySize;
    serverOpt.logSize = opt.logSize;
    wd::server::WsServer server;
    if (!server.start(serverOpt, &error)) {
        wd::logError("listen failed: " + (error.empty() ? std::string("unknown") : error));
        return 1;
    }
    wd::logInfo("console: http://0.0.0.0:" + std::to_string(opt.port) + "/");
    wd::logInfo("device WS: ws://<host>:" + std::to_string(opt.port) + "/ws");
    wd::logInfo("device token: " + (opt.token.empty() ? std::string("(disabled)") : "(enabled)"));

    std::atomic<bool> done{false};
    std::thread stopper([&]() {
        while (g_stop == 0 && !done.load()) wd::sleepMs(200);
        if (g_stop != 0) server.requestStop();
    });
    const int rc = server.run();
    done.store(true);
    if (stopper.joinable()) stopper.join();
    wd::net::cleanup();
    return rc;
}
