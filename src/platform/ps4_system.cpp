#include "pscordia/platform/ps4_system.hpp"
#include "pscordia/core/config.hpp"
#include "pscordia/core/logger.hpp"

#include <cstdio>
#include <cstdlib>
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

}  // namespace pscordia
