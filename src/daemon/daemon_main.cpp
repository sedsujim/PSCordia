#include "pscordia/core/config.hpp"
#include "pscordia/core/logger.hpp"
#include "pscordia/daemon/daemon_runtime.hpp"
#include "pscordia/platform/ps4_daemon_system.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace {

void appendBootMark(const char* text) {
    mkdir("/data/pscordia", 0777);
    const int fd = open("/data/pscordia/daemon_boot.txt", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        (void)write(fd, text, std::strlen(text));
        close(fd);
    }
}

void appendBootHex(const char* label, uint64_t val) {
    char buf[96];
    size_t idx = 0;
    for (size_t i = 0; label[i] != '\0' && idx + 24 < sizeof(buf); ++i) {
        buf[idx++] = label[i];
    }
    buf[idx++] = '0';
    buf[idx++] = 'x';
    static const char kHex[] = "0123456789ABCDEF";
    bool started = false;
    for (int shift = 60; shift >= 0; shift -= 4) {
        const uint8_t nib = static_cast<uint8_t>((val >> shift) & 0xFu);
        if (nib != 0 || started || shift == 0) {
            buf[idx++] = kHex[nib];
            started = true;
        }
    }
    buf[idx++] = '\n';
    buf[idx] = '\0';
    appendBootMark(buf);
}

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
    buf[idx] = '\0';

    appendBootMark(buf);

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

__attribute__((constructor))
void onDaemonCtor() {
    appendBootMark("ctor\n");
    std::signal(SIGSEGV, &crashSignalHandler);
    std::signal(SIGABRT, &crashSignalHandler);
    std::signal(SIGBUS, &crashSignalHandler);
    std::signal(SIGILL, &crashSignalHandler);
    std::signal(SIGFPE, &crashSignalHandler);
}

void onSignal(int /*sig*/) {
    gRunning.store(false);
}

}  // namespace

#ifdef __PS4__
extern "C" {
int32_t __real_sceKernelReserveVirtualRange(void** addr, size_t len, int32_t flags, size_t alignment);
int32_t __real_sceKernelMapNamedSystemFlexibleMemory(void** addr, size_t len, int32_t prot, int32_t flags, const char* name);
void* __real_sceLibcMspaceCreate(const char* name, void* base, size_t capacity, uint32_t flag);

static size_t gDaemonReservedSize = 0;
static size_t gDaemonMappedHeapSize = 0;
static constexpr size_t kPacbrewDefaultHeap = 0xA0000000u;  // 2.5 GB hardcoded in PacBrew malloc_init
static constexpr size_t kDaemonHeapCandidates[] = {
    24u * 1024u * 1024u,
    20u * 1024u * 1024u,
    16u * 1024u * 1024u,
    12u * 1024u * 1024u,
    8u * 1024u * 1024u,
    6u * 1024u * 1024u,
    4u * 1024u * 1024u
};

int32_t __wrap_sceKernelReserveVirtualRange(void** addr, size_t len, int32_t flags, size_t alignment) {
    if (len >= kPacbrewDefaultHeap) {
        int32_t lastRc = -1;
        for (size_t sz : kDaemonHeapCandidates) {
            lastRc = __real_sceKernelReserveVirtualRange(addr, sz, flags, alignment);
            if (lastRc == 0) {
                gDaemonReservedSize = sz;
                appendBootHex("reserve_sz=", sz);
                return 0;
            }
            appendBootHex("reserve_fail=", static_cast<uint32_t>(lastRc));
        }
        return lastRc;
    }
    return __real_sceKernelReserveVirtualRange(addr, len, flags, alignment);
}

int32_t __wrap_sceKernelMapNamedSystemFlexibleMemory(void** addr, size_t len, int32_t prot, int32_t flags, const char* name) {
    if (len >= kPacbrewDefaultHeap) {
        int32_t lastRc = -1;
        for (size_t sz : kDaemonHeapCandidates) {
            if (gDaemonReservedSize > 0 && sz > gDaemonReservedSize) {
                continue;
            }
            lastRc = __real_sceKernelMapNamedSystemFlexibleMemory(addr, sz, prot, flags, name);
            if (lastRc == 0) {
                gDaemonMappedHeapSize = sz;
                appendBootHex("map_fmem_sz=", sz);
                return 0;
            }
            appendBootHex("map_fmem_fail=", static_cast<uint32_t>(lastRc));
        }
        return lastRc;
    }
    return __real_sceKernelMapNamedSystemFlexibleMemory(addr, len, prot, flags, name);
}

void* __wrap_sceLibcMspaceCreate(const char* name, void* base, size_t capacity, uint32_t flag) {
    if (capacity >= kPacbrewDefaultHeap && gDaemonMappedHeapSize > 0) {
        void* ms = __real_sceLibcMspaceCreate(name, base, gDaemonMappedHeapSize, flag);
        appendBootHex("mspace_ptr=", reinterpret_cast<uintptr_t>(ms));
        return ms;
    }
    return __real_sceLibcMspaceCreate(name, base, capacity, flag);
}
}
#endif

int main() {
    using namespace pscordia;

    appendBootMark("main\n");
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
