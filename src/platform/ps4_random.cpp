#include "pscordia/platform/ps4_random.hpp"
#include "pscordia/core/logger.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <sodium.h>
#if PSCORDIA_ENABLE_DAVE
#include <openssl/rand.h>
#endif

#ifdef __PS4__
#include <orbis/Sysmodule.h>
#include <unistd.h>
extern "C" {
// Carga dinámica en runtime para evitar DT_NEEDED hacia libSceRandom.so en daemons del sistema (gdd).
int32_t sceKernelLoadStartModule(const char* name, size_t args, const void* argp, uint32_t flags, void* opt, int32_t* res);
int32_t sceKernelDlsym(int32_t handle, const char* symbol, void** addrp);
long __real_sysconf(int name);
long __wrap_sysconf(int name) {
    if (name == _SC_PAGESIZE || name == _SC_PAGE_SIZE) {
        return 16384L;  // PS4 Orbis OS page size (16 KiB)
    }
    return __real_sysconf(name);
}
}
#endif

namespace pscordia {

namespace {

constexpr size_t kSceRandomMaxChunk = 64;
std::once_flag gCryptoInitFlag;
std::atomic<uint64_t> gFallbackSeq{0x9E3779B97F4A7C15ULL};
#ifdef __PS4__
using SceRandomFn = int32_t (*)(void*, size_t);
std::atomic<SceRandomFn> gSceRandomFn{nullptr};
#endif

void sodiumMisuseCallback() {
    PSC_LOG_ERROR("CRYPTO", "libsodium triggered sodium_misuse()!");
}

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
    const SceRandomFn rndFn = gSceRandomFn.load(std::memory_order_acquire);
    if (rndFn) {
        while (offset < len) {
            const size_t chunk = (len - offset) > kSceRandomMaxChunk ? kSceRandomMaxChunk : (len - offset);
            if (rndFn(dst + offset, chunk) != 0) {
                break;
            }
            offset += chunk;
        }
    }
#endif

    if (offset < len) {
        const auto nowNs = static_cast<uint64_t>(
            std::chrono::system_clock::now().time_since_epoch().count());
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
        PSC_LOG_INFO("CRYPTO", "initPs4Crypto() enter");
#ifdef __PS4__
        const int32_t modRc = sceSysmoduleLoadModule(ORBIS_SYSMODULE_RANDOM);
        const int32_t rndHandle = sceKernelLoadStartModule("/system/common/lib/libSceRandom.sprx", 0, nullptr, 0, nullptr, nullptr);
        void* sym = nullptr;
        if (rndHandle >= 0 && sceKernelDlsym(rndHandle, "sceRandomGetRandomNumber", &sym) == 0 && sym) {
            gSceRandomFn.store(reinterpret_cast<SceRandomFn>(sym), std::memory_order_release);
            PSC_LOG_INFO("CRYPTO", "libSceRandom loaded dynamically (sysmod=" + std::to_string(modRc) + ")");
        } else {
            PSC_LOG_WARN("CRYPTO", "libSceRandom dynamic load unavailable (sysmod=" + std::to_string(modRc) +
                         ", h=" + std::to_string(rndHandle) + "); fallback PRNG enabled");
        }
        uint8_t probe[16]{};
        fillRandomBytes(probe, sizeof(probe));
        PSC_LOG_INFO("CRYPTO", "RNG probe ok");
        randombytes_set_implementation(&gOrbisRandomImpl);
#endif
        sodium_set_misuse_handler(&sodiumMisuseCallback);
#ifdef __PS4__
        const long ps = sysconf(_SC_PAGESIZE);
        PSC_LOG_INFO("CRYPTO", "sysconf(_SC_PAGESIZE)=" + std::to_string(ps));
#endif
        if (sodium_init() < 0) {
            PSC_LOG_ERROR("CRYPTO", "sodium_init() returned < 0");
        } else {
            PSC_LOG_INFO("CRYPTO", "libsodium + PS4 entropy initialized");
        }
#if PSCORDIA_ENABLE_DAVE
        uint8_t osslSeed[64]{};
        fillRandomBytes(osslSeed, sizeof(osslSeed));
        RAND_add(osslSeed, sizeof(osslSeed), 64.0);
        uint8_t osslProbe[16]{};
        const int osslOk = RAND_bytes(osslProbe, sizeof(osslProbe));
        PSC_LOG_INFO("CRYPTO", "OpenSSL RAND_bytes probe rc=" + std::to_string(osslOk));
#endif
    });
}

}  // namespace pscordia

#ifdef __PS4__
extern "C" int getentropy(void* buf, size_t len) {
    if (!buf || len > 256) {
        errno = EIO;
        return -1;
    }
    pscordia::fillRandomBytes(buf, len);
    return 0;
}
#endif
