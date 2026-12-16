#include "pscordia/platform/ps4_random.hpp"
#include "pscordia/core/logger.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <sodium.h>

#ifdef __PS4__
#include <orbis/Sysmodule.h>
extern "C" {
// No incluir <orbis/Random.h> porque declara `void sceRandomGetRandomNumber();` sin argumentos.
int32_t sceRandomGetRandomNumber(void* buf, size_t size);
}
#endif

namespace pscordia {

namespace {

constexpr size_t kSceRandomMaxChunk = 64;
std::once_flag gCryptoInitFlag;
std::atomic<uint64_t> gFallbackSeq{0x9E3779B97F4A7C15ULL};

uint64_t splitMix64Next(uint64_t& state) {
    state += 0x9E3779B97F4A7C15ULL;
    uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

const char* orbisRandomName() {
    return "orbis_sceRandom";
}

uint32_t orbisRandomU32() {
    uint32_t val = 0;
    fillRandomBytes(&val, sizeof(val));
    return val;
}

void orbisRandomStir() {}

void orbisRandomBuf(void* const buf, const size_t size) {
    fillRandomBytes(buf, size);
}

randombytes_implementation gOrbisRandomImpl = {
    orbisRandomName,
    orbisRandomU32,
    orbisRandomStir,
    nullptr,
    orbisRandomBuf,
    nullptr
};

}  // namespace

void fillRandomBytes(void* buf, size_t len) {
    if (!buf || len == 0) {
        return;
    }

    auto* dst = static_cast<uint8_t*>(buf);
    size_t offset = 0;

#ifdef __PS4__
    while (offset < len) {
        const size_t chunk = (len - offset) > kSceRandomMaxChunk ? kSceRandomMaxChunk : (len - offset);
        if (sceRandomGetRandomNumber(dst + offset, chunk) != 0) {
            break;
        }
        offset += chunk;
    }
#endif

    if (offset < len) {
        const auto nowNs = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        uint64_t st = nowNs ^ gFallbackSeq.fetch_add(0xD6E8FEB86659FD93ULL, std::memory_order_relaxed);
        while (offset < len) {
            const uint64_t rnd = splitMix64Next(st);
            const size_t n = (len - offset) < sizeof(rnd) ? (len - offset) : sizeof(rnd);
            std::memcpy(dst + offset, &rnd, n);
            offset += n;
        }
    }
}

int mbedtlsPs4EntropySource(void* /*data*/, unsigned char* output, size_t len, size_t* olen) {
    if (!output || !olen) {
        return -1;
    }
    fillRandomBytes(output, len);
    *olen = len;
    return 0;
}

void initPs4Crypto() {
    std::call_once(gCryptoInitFlag, []() {
#ifdef __PS4__
        const int32_t modRc = sceSysmoduleLoadModule(ORBIS_SYSMODULE_RANDOM);
        if (modRc < 0) {
            PSC_LOG_WARN("CRYPTO", "sceSysmoduleLoadModule(ORBIS_SYSMODULE_RANDOM) failed; fallback PRNG enabled");
        }
        randombytes_set_implementation(&gOrbisRandomImpl);
#endif
        if (sodium_init() < 0) {
            PSC_LOG_ERROR("CRYPTO", "sodium_init() returned < 0");
        } else {
            PSC_LOG_INFO("CRYPTO", "libsodium + PS4 entropy initialized");
        }
    });
}

}  // namespace pscordia
