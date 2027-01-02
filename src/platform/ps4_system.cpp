#include "pscordia/platform/ps4_system.hpp"
#include "pscordia/platform/ps4_daemon_installer.hpp"
#include "pscordia/core/config.hpp"
#include "pscordia/core/logger.hpp"

#include <cstdio>
#include <cstdlib>
#include <curl/curl.h>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __PS4__
#include <orbis/CommonDialog.h>
#include <orbis/Net.h>
#include <orbis/NetCtl.h>
#include <orbis/Sysmodule.h>
#include <orbis/UserService.h>
#include <orbis/libkernel.h>
extern "C" {
struct PscLncAppParam {
    uint32_t size;
    uint32_t user_id;
    uint32_t app_opt;
    uint64_t crash_report;
    uint32_t check_flag;
};
int32_t sceSystemServiceLoadExec(const char* path, const char* args[]);
int32_t sceSystemServiceLaunchApp(const char* titleId, const char* argv[], PscLncAppParam* param);
}
#endif

namespace pscordia {

Ps4System::~Ps4System() {
    shutdown();
}

bool Ps4System::initAfterSdl() {
    if (initialized_) {
        return true;
    }

#ifdef __PS4__
    // SDL_Init(SDL_INIT_VIDEO) ya cargó SYSTEM_SERVICE, USER_SERVICE, PAD y AUDIOOUT
    // e inicializó sceUserServiceInitialize. Cargamos solo los módulos extra:
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NETCTL);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_COMMON_DIALOG);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_AUDIOOUT);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_AUDIOIN);

    if (sceSysmoduleLoadModule(ORBIS_SYSMODULE_IME_DIALOG) < 0) {
        PSC_LOG_WARN("UI-SYS", "sceSysmoduleLoadModule(ORBIS_SYSMODULE_IME_DIALOG) failed");
    }

    if (sceUserServiceGetInitialUser(&userId_) < 0) {
        userId_ = 0x10000000;
        PSC_LOG_WARN("UI-SYS", "Using fallback initial userId");
    }

    if (sceCommonDialogInitialize() < 0) {
        PSC_LOG_WARN("UI-SYS", "sceCommonDialogInitialize failed");
    }

    if (sceNetInit() >= 0 && sceNetCtlInit() >= 0) {
        netReady_ = true;
    } else {
        PSC_LOG_ERROR("UI-SYS", "sceNetInit / sceNetCtlInit failed");
    }
#else
    userId_ = 1;
    netReady_ = true;
#endif

    bootstrapDataAssets();
    curl_global_init(CURL_GLOBAL_DEFAULT);
    initialized_ = true;
    PSC_LOG_INFO("UI-SYS", "Ps4System initialized (after SDL2)");
    return true;
}

void Ps4System::bootstrapDataAssets() {
    ensureDataDirectory(kDefaultDataDir);

    struct stat dstSt {};
    if (stat(kDefaultDataCaBundlePath, &dstSt) == 0 && dstSt.st_size > 0) {
        return;
    }

    std::ifstream src(kDefaultAppCaBundlePath, std::ios::binary);
    if (!src.is_open()) {
        return;
    }
    std::ofstream dst(kDefaultDataCaBundlePath, std::ios::binary | std::ios::trunc);
    if (!dst.is_open()) {
        return;
    }
    dst << src.rdbuf();
    PSC_LOG_INFO("UI-SYS", "Bootstrapped CA bundle to /data/pscordia/cacert.pem");
}

void Ps4System::shutdown() {
    if (!initialized_) {
        return;
    }
#ifdef __PS4__
    if (netReady_) {
        sceNetCtlTerm();
        sceNetTerm();
        netReady_ = false;
    }
#endif
    initialized_ = false;
}

[[noreturn]] void Ps4System::exitApp() {
    shutdown();
#ifdef __PS4__
    sceSystemServiceLoadExec("exit", nullptr);
    while (true) {
    }
#else
    std::exit(0);
#endif
}

bool Ps4System::isDaemonInstalled(const char* titleId) const {
    if (!titleId || !*titleId) {
        return false;
    }
    // 1) Direct stat (works if unsandboxed)
    const std::string path = std::string("/system/vsh/app/") + titleId + "/eboot.bin";
    struct stat st {};
    if (stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 16384) {
        return true;
    }
    // 2) Sandbox-visible marker written by 1-click installer or previous daemon boot
    if (stat(kDaemonInstalledMarkerPath, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        PSC_LOG_INFO("UI-SYS", "Found /data/pscordia/daemon_installed.txt marker");
        return true;
    }
    if (stat("/data/pscordia/daemon_boot.txt", &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        PSC_LOG_INFO("UI-SYS", "Found /data/pscordia/daemon_boot.txt (daemon previously booted)");
        return true;
    }
    // 3) Fast loopback probe via GoldHEN FTP (detects existing/manual FTP installs from inside sandbox)
    if (probeDaemonInstalledViaGoldHenFtp(titleId)) {
        return true;
    }
    return false;
}

bool Ps4System::tryLaunchDaemon(const char* titleId) {
    if (!titleId || !*titleId) {
        return false;
    }
    // Never call sceSystemServiceLaunchApp / libSceLncUtil if PSCD00002 is not installed!
    // Otherwise Orbis OS pops up CE-40841-7 ("Cannot start the application") on FW 9.00 / 10.01+.
    if (!isDaemonInstalled(titleId)) {
        PSC_LOG_INFO("UI-SYS", std::string("Daemon ") + titleId + " not installed in /system/vsh/app; using embedded mode");
        return false;
    }
#ifdef __PS4__
    PscLncAppParam param {};
    param.size = sizeof(PscLncAppParam);
    param.user_id = 0xFFFFFFFFu;
    param.app_opt = 0;
    param.crash_report = 0;
    param.check_flag = 2u;  // SkipSystemUpdateCheck
    const int32_t rc = sceSystemServiceLaunchApp(titleId, nullptr, &param);
    {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "sceSystemServiceLaunchApp(%s) rc=0x%08X", titleId, static_cast<unsigned>(rc));
        PSC_LOG_INFO("UI-SYS", buf);
    }
    if (rc >= 0 || static_cast<uint32_t>(rc) == 0x80940004u) {
        return true;
    }

    const int32_t lncMod = static_cast<int32_t>(
        sceKernelLoadStartModule("/system/common/lib/libSceLncUtil.sprx", 0, nullptr, 0, nullptr, nullptr));
    if (lncMod >= 0) {
        using LncInitFn = int32_t (*)(void);
        using LncLaunchFn = uint32_t (*)(const char*, const char*[], PscLncAppParam*);
        void* pInit = nullptr;
        void* pLaunch = nullptr;
        sceKernelDlsym(lncMod, "sceLncUtilInitialize", &pInit);
        sceKernelDlsym(lncMod, "sceLncUtilLaunchApp", &pLaunch);
        auto fnInit = reinterpret_cast<LncInitFn>(pInit);
        auto fnLaunch = reinterpret_cast<LncLaunchFn>(pLaunch);
        if (fnInit) {
            fnInit();
        }
        if (fnLaunch) {
            const uint32_t lrc = fnLaunch(titleId, nullptr, &param);
            char lbuf[128];
            std::snprintf(lbuf, sizeof(lbuf), "sceLncUtilLaunchApp(%s) rc=0x%08X", titleId, static_cast<unsigned>(lrc));
            PSC_LOG_INFO("UI-SYS", lbuf);
            if (((lrc & 0x80000000u) == 0) || (lrc == 0x80940004u)) {
                return true;
            }
        }
    } else {
        char lbuf[96];
        std::snprintf(lbuf, sizeof(lbuf), "libSceLncUtil.sprx load failed: 0x%08X", static_cast<unsigned>(lncMod));
        PSC_LOG_WARN("UI-SYS", lbuf);
    }
    // If both launch paths failed with "not found" (e.g. user manually removed PSCD00002),
    // clear stale marker so future boots don't repeatedly show CE-40841-7.
    if (static_cast<uint32_t>(rc) == 0x80940002u || static_cast<uint32_t>(rc) == 0x80940009u) {
        unlink(kDaemonInstalledMarkerPath);
    }
    return false;
#else
    return false;
#endif
}

}  // namespace pscordia
