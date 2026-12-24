#pragma once

#include <string>

namespace pscordia {

/**
 * Installs or updates the bundled background daemon (PSCD00002) from
 * /app0/assets/daemon/{eboot.bin, param.sfo} to /system/vsh/app/PSCD00002/
 * using GoldHEN's local FTP server (127.0.0.1:2121 + MTRW).
 *
 * Firmware-agnostic (works on 5.05 through 12.52+/14.04) and strictly opt-in.
 */
bool installBundledDaemonViaGoldHenFtp(std::string& outMessage, bool spanish);

/**
 * Fast loopback probe against GoldHEN FTP (127.0.0.1:2121) to check whether
 * /system/vsh/app/<titleId>/eboot.bin exists outside the PS4 app sandbox.
 */
bool probeDaemonInstalledViaGoldHenFtp(const char* titleId);

constexpr const char* kDaemonInstalledMarkerPath = "/data/pscordia/daemon_installed.txt";

}  // namespace pscordia
