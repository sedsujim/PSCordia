#pragma once

/**
 * Explicit fixed-width C ABI for libSceAudioOut on Orbis OS.
 *
 * PacBrew ps4-openorbis-headers defines OrbisAudioOutPort with only MAIN=0 in
 * an enum without a fixed underlying type, so casting VOICE (2), PERSONAL (3),
 * or AUX (127) to OrbisAudioOutPort is undefined behavior in C++17 (flagged by
 * UBSan). Isolating the raw C prototypes here keeps all port values in int32_t.
 */

#ifdef __PS4__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PS4_AUDIO_OUT_PARAM_FORMAT_S16_STEREO 1u

int32_t sceAudioOutInit(void);
int32_t sceAudioOutOpen(int32_t userId,
                        int32_t type,
                        int32_t index,
                        uint32_t len,
                        uint32_t freq,
                        uint32_t param);
int32_t sceAudioOutSetVolume(int32_t handle, int32_t flag, int32_t* vol);
int32_t sceAudioOutOutput(int32_t handle, const void* ptr);
int32_t sceAudioOutClose(int32_t handle);

#ifdef __cplusplus
}
#endif

#endif  // __PS4__
