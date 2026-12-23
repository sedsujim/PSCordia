#include "pscordia/platform/ps4_daemon_system.hpp"
#include "pscordia/core/logger.hpp"

#include <cstdio>

#ifdef __PS4__
#include <orbis/Net.h>
#include <orbis/NetCtl.h>
#include <orbis/Sysmodule.h>
#include <orbis/UserService.h>
extern "C" {
int32_t sceSystemServiceRegisterDaemon(void);
int32_t sceUserServiceGetForegroundUser(int32_t* userId);
}
#endif

namespace pscordia {

Ps4DaemonSystem::~Ps4DaemonSystem() {
    shutdown();
}

bool Ps4DaemonSystem::init() {
    if (initialized_) {
        return true;
    }

#ifdef __PS4__
    // Cargar módulos internos cuando se ejecuta como daemon de sistema
    auto loadIntMod = [](const char* label, OrbisSysModuleInternal id) {
        const uint32_t rc = sceSysmoduleLoadModuleInternal(id);
        char buf[80];
        std::snprintf(buf, sizeof(buf), "LoadModuleInternal(%s)=0x%08X", label, static_cast<unsigned>(rc));
        PSC_LOG_INFO("DMN-SYS", buf);
    };
    loadIntMod("SYSTEM_SERVICE", ORBIS_SYSMODULE_INTERNAL_SYSTEM_SERVICE);
    loadIntMod("USER_SERVICE", ORBIS_SYSMODULE_INTERNAL_USER_SERVICE);
    loadIntMod("NET", ORBIS_SYSMODULE_INTERNAL_NET);
    loadIntMod("NETCTL", ORBIS_SYSMODULE_INTERNAL_NETCTL);
    loadIntMod("AUDIOOUT", ORBIS_SYSMODULE_INTERNAL_AUDIOOUT);
    loadIntMod("AUDIOIN", ORBIS_SYSMODULE_INTERNAL_AUDIOIN);
    loadIntMod("AV_CAPTURE", ORBIS_SYSMODULE_INTERNAL_AV_CAPTURE);

    const int32_t regRc = sceSystemServiceRegisterDaemon();
    {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "sceSystemServiceRegisterDaemon rc=0x%08X", static_cast<unsigned>(regRc));
        PSC_LOG_INFO("DMN-SYS", buf);
    }

    OrbisUserServiceInitializeParams usParams {};
    usParams.priority = 256;
    const int32_t usRc = sceUserServiceInitialize(&usParams);
    if (usRc < 0) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "sceUserServiceInitialize: 0x%08X", static_cast<unsigned>(usRc));
        PSC_LOG_WARN("DMN-SYS", buf);
    }

    if (sceUserServiceGetForegroundUser(&userId_) < 0 && sceUserServiceGetInitialUser(&userId_) < 0) {
        userId_ = 0x10000000;
        PSC_LOG_WARN("DMN-SYS", "Using fallback initial userId");
    } else {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "Active userId=0x%08X", static_cast<unsigned>(userId_));
        PSC_LOG_INFO("DMN-SYS", buf);
    }

    const int32_t netRc = sceNetInit();
    const int32_t netCtlRc = sceNetCtlInit();
    if (netRc >= 0 && netCtlRc >= 0) {
        netReady_ = true;
        PSC_LOG_INFO("DMN-SYS", "sceNetInit & sceNetCtlInit ready");
    } else {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "sceNetInit=0x%08X sceNetCtlInit=0x%08X",
                      static_cast<unsigned>(netRc), static_cast<unsigned>(netCtlRc));
        PSC_LOG_ERROR("DMN-SYS", buf);
    }
#else
    userId_ = 1;
    netReady_ = true;
#endif

    initialized_ = true;
    PSC_LOG_INFO("DMN-SYS", "Ps4DaemonSystem initialized");
    return true;
}

void Ps4DaemonSystem::shutdown() {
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
