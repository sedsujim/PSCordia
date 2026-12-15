#include "pscordia/platform/ps4_system.hpp"
#include "pscordia/core/config.hpp"
#include "pscordia/core/logger.hpp"

#include <cstdio>
#include <fstream>
#include <sys/stat.h>

#ifdef __PS4__
#include <orbis/CommonDialog.h>
#include <orbis/Net.h>
#include <orbis/NetCtl.h>
#include <orbis/Sysmodule.h>
#include <orbis/SystemService.h>
#include <orbis/UserService.h>
#endif

namespace pscordia {

Ps4System::~Ps4System() {
    shutdown();
}

bool Ps4System::init() {
    if (initialized_) {
        return true;
    }

#ifdef __PS4__
    int32_t rc = sceUserServiceInitialize(nullptr);
    if (rc < 0) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "sceUserServiceInitialize: 0x%08X", static_cast<unsigned>(rc));
        PSC_LOG_WARN("UI-SYS", buf);
    }

    if (sceUserServiceGetInitialUser(&userId_) < 0) {
        userId_ = 0x10000000;
        PSC_LOG_WARN("UI-SYS", "Using fallback initial userId");
    }

    if (sceSysmoduleLoadModule(ORBIS_SYSMODULE_IME_DIALOG) < 0) {
        PSC_LOG_WARN("UI-SYS", "sceSysmoduleLoadModule(ORBIS_SYSMODULE_IME_DIALOG) failed");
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
    initialized_ = true;
    PSC_LOG_INFO("UI-SYS", "Ps4System initialized");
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

void Ps4System::hideSplash() {
#ifdef __PS4__
    sceSystemServiceHideSplashScreen();
#endif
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

}  // namespace pscordia
