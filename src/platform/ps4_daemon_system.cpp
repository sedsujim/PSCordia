#include "pscordia/platform/ps4_daemon_system.hpp"
#include "pscordia/core/logger.hpp"

#include <cstdio>

#ifdef __PS4__
#include <orbis/Net.h>
#include <orbis/NetCtl.h>
#include <orbis/Sysmodule.h>
#include <orbis/SystemService.h>
#include <orbis/UserService.h>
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
    // Cargar módulos internos cuando se ejecuta como payload GoldHEN o daemon
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SYSTEM_SERVICE);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_USER_SERVICE);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NETCTL);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_AUDIOOUT);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_AUDIOIN);

    const int32_t daemonRc = sceSystemServiceRegisterDaemon();
    if (daemonRc < 0) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "sceSystemServiceRegisterDaemon returned 0x%08X (ok in GoldHEN payload)", static_cast<unsigned>(daemonRc));
        PSC_LOG_INFO("DMN-SYS", buf);
    }

    const int32_t usRc = sceUserServiceInitialize(nullptr);
    if (usRc < 0) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "sceUserServiceInitialize: 0x%08X", static_cast<unsigned>(usRc));
        PSC_LOG_WARN("DMN-SYS", buf);
    }

    if (sceUserServiceGetInitialUser(&userId_) < 0) {
        userId_ = 0x10000000;
        PSC_LOG_WARN("DMN-SYS", "Using fallback initial userId");
    }

    if (sceNetInit() >= 0 && sceNetCtlInit() >= 0) {
        netReady_ = true;
    } else {
        PSC_LOG_ERROR("DMN-SYS", "sceNetInit / sceNetCtlInit failed");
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
