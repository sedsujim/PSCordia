#include "pscordia/core/config.hpp"
#include "pscordia/core/logger.hpp"
#include "pscordia/daemon/daemon_runtime.hpp"
#include "pscordia/platform/ps4_daemon_system.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <thread>
#include <unistd.h>

namespace {

std::atomic<bool> gRunning{true};

void writeDaemonCrashLog(int sig) {
    char buf[48];
    int idx = 0;
    const char prefix[] = "\n[CRASH] signal=";
    for (size_t i = 0; i < sizeof(prefix) - 1; ++i) {
        buf[idx++] = prefix[i];
    }

    int s = sig;
    if (s < 0) {
        buf[idx++] = '-';
        s = -s;
    }
    char num[16];
    int nlen = 0;
    do {
        num[nlen++] = static_cast<char>('0' + (s % 10));
        s /= 10;
    } while (s > 0 && nlen < 16);
    for (int i = nlen - 1; i >= 0; --i) {
        buf[idx++] = num[i];
    }
    buf[idx++] = '\n';

    const int fd = open("/data/pscordia/pscordiad.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        (void)write(fd, buf, static_cast<size_t>(idx));
        close(fd);
    }
}

void crashSignalHandler(int sig) {
    writeDaemonCrashLog(sig);
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}

void onSignal(int /*sig*/) {
    gRunning.store(false);
}

}  // namespace

int main() {
    using namespace pscordia;

    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGSEGV, &crashSignalHandler);
    std::signal(SIGABRT, &crashSignalHandler);
    std::signal(SIGBUS, &crashSignalHandler);
    std::signal(SIGILL, &crashSignalHandler);
    std::signal(SIGFPE, &crashSignalHandler);
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    ensureDataDirectory(kDefaultDataDir);
    Logger::instance().setFilePath(kDefaultDaemonLogPath, true);
    PSC_LOG_INFO("DAEMON", "PSCordia Daemon (PSCD00002) starting...");

    Ps4DaemonSystem sys;
    sys.init();

    DaemonRuntime runtime;
    runtime.start(sys.userId(), true);

    while (gRunning.load() && runtime.isRunning()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    runtime.stop();
    sys.shutdown();
    return 0;
}
