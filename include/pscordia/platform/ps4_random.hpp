#pragma once

#include <cstddef>

namespace pscordia {

/**
 * Inicializa el generador aleatorio nativo de PS4 (sceRandomGetRandomNumber),
 * registra una implementación custom de randombytes para libsodium (evitando /dev/urandom)
 * y llama a sodium_init() de forma segura.
 */
void initPs4Crypto();

void fillRandomBytes(void* buf, size_t len);

// Callback compatible con mbedtls_entropy_add_source (MBEDTLS_ENTROPY_SOURCE_STRONG)
int mbedtlsPs4EntropySource(void* data, unsigned char* output, size_t len, size_t* olen);

}  // namespace pscordia
