#include "pscordia/core/config.hpp"
#include "pscordia/core/logger.hpp"
#include "pscordia/daemon/daemon_runtime.hpp"
#include "pscordia/platform/ps4_daemon_system.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <thread>

namespace {

std::atomic<bool> gRunning{true};

void onSignal(int /*sig*/) {
    gRunning.store(false);
}

}  // namespace

int main() {
    using namespace pscordia;

    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    Ps4DaemonSystem sys;
    sys.init();

    ensureDataDirectory(kDefaultDataDir);
    Logger::instance().setFilePath(kDefaultDaemonLogPath, true);

    DaemonRuntime runtime;
    runtime.start(sys.userId(), true);

    while (gRunning.load() && runtime.isRunning()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    runtime.stop();
    sys.shutdown();
    return 0;
}
