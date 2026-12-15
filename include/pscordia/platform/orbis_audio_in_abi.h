#pragma once

/**
 * ABI explícita de libSceAudioIn para OpenOrbis PS4 Toolchain.
 * El header upstream <orbis/AudioIn.h> declara prototipos vacíos `void sceAudioInOpen();`,
 * por lo que este archivo aísla las firmas reales de Orbis OS.
 */

#ifdef __PS4__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PS4_AUDIO_IN_PORT_TYPE_VOICE 0u

int32_t sceAudioInInit(void);
int32_t sceAudioInOpen(int32_t userId,
                       uint32_t type,
                       uint32_t index,
                       uint32_t len,
                       uint32_t freq,
                       uint32_t param);
int32_t sceAudioInInput(int32_t handle, void* ptr);
int32_t sceAudioInClose(int32_t handle);

#ifdef __cplusplus
}
#endif

#endif  // __PS4__
