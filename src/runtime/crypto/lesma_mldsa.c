/*
 * The mldsa-native part of liblesma_crypto.a (see lesma_crypto.h): ML-DSA-65 (FIPS 204), pure and
 * hedged, compiled as one unit with mldsa-native's portable C code, whose own functions stay
 * static.
 */
#define MLD_CONFIG_PARAMETER_SET 65
#define MLD_CONFIG_NAMESPACE_PREFIX lesma_mldsa65
#define MLD_CONFIG_INTERNAL_API_QUALIFIER static
#define MLD_CONFIG_EXTERNAL_API_QUALIFIER static
/* Randomness comes from the caller (the Lesma side reads the operating system's source). */
#define MLD_CONFIG_NO_RANDOMIZED_API

#include "lesma_crypto.h"

#include "mldsa_native.h"
#include "mldsa_native.c"
#include "monocypher.h"

enum {
  LESMA_MLDSA65_SK = 4032,
  LESMA_MLDSA65_PK = 1952,
  LESMA_MLDSA65_SIG = 3309,
  /* 0x00 || len(ctx) || ctx, for a context of at most 255 bytes (FIPS 204, algorithm 2). */
  LESMA_MLDSA_PREFIX_MAX = 2 + 255,
};

int32_t lesma_crypto_mldsa65_public_key(uint8_t publicKey[1952], const uint8_t seed[32]) {
  uint8_t secretKey[LESMA_MLDSA65_SK];
  int const status = lesma_mldsa65_keypair_internal(publicKey, secretKey, seed);
  crypto_wipe(secretKey, sizeof secretKey);
  return status;
}

/* The domain-separation prefix of pure ML-DSA; 0 when the context is too long. */
static size_t lesma_mldsa_prefix(uint8_t prefix[LESMA_MLDSA_PREFIX_MAX], const uint8_t *context,
                                 int64_t contextSize) {
  if (contextSize < 0 || contextSize > 255) {
    return 0;
  }
  prefix[0] = 0;
  prefix[1] = (uint8_t)contextSize;
  for (int64_t i = 0; i < contextSize; ++i) {
    prefix[2 + i] = context[i];
  }
  return (size_t)(2 + contextSize);
}

int32_t lesma_crypto_mldsa65_sign(uint8_t signature[3309], const uint8_t *message, int64_t size,
                                  const uint8_t *context, int64_t contextSize,
                                  const uint8_t seed[32], const uint8_t randomness[32]) {
  uint8_t prefix[LESMA_MLDSA_PREFIX_MAX];
  size_t const prefixSize = lesma_mldsa_prefix(prefix, context, contextSize);
  if (prefixSize == 0 || size < 0) {
    return -1;
  }
  uint8_t publicKey[LESMA_MLDSA65_PK];
  uint8_t secretKey[LESMA_MLDSA65_SK];
  int status = lesma_mldsa65_keypair_internal(publicKey, secretKey, seed);
  if (status == 0) {
    /* Hedged signing: fresh randomness, as FIPS 204 recommends over the deterministic variant. */
    status = lesma_mldsa65_signature_internal(signature, message, (size_t)size, prefix, prefixSize,
                                              randomness, secretKey, 0);
  }
  crypto_wipe(secretKey, sizeof secretKey);
  return status;
}

int32_t lesma_crypto_mldsa65_verify(const uint8_t *signature, int64_t signatureSize,
                                    const uint8_t *message, int64_t size, const uint8_t *context,
                                    int64_t contextSize, const uint8_t publicKey[1952]) {
  uint8_t prefix[LESMA_MLDSA_PREFIX_MAX];
  size_t const prefixSize = lesma_mldsa_prefix(prefix, context, contextSize);
  if (prefixSize == 0 || size < 0 || signatureSize != LESMA_MLDSA65_SIG) {
    return -1;
  }
  return lesma_mldsa65_verify_internal(signature, message, (size_t)size, prefix, prefixSize,
                                       publicKey, 0);
}
