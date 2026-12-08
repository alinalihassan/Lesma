/*
 * The Monocypher half of liblesma_crypto.a (see lesma_crypto.h): authenticated encryption,
 * BLAKE2b, Argon2id, X25519 and Ed25519.
 */
#include "lesma_crypto.h"

#include <stdlib.h>

#include "monocypher-ed25519.h"
#include "monocypher.h"

/* Sizes Lesma passes are ints: anything negative is a caller bug, refused rather than wrapped. */
static int lesma_size_ok(int64_t size) {
  return size >= 0;
}

int32_t lesma_crypto_wipe(uint8_t *data, int64_t size) {
  if (!lesma_size_ok(size)) {
    return -1;
  }
  crypto_wipe(data, (size_t)size);
  return 0;
}

int32_t lesma_crypto_aead_seal(uint8_t *ciphertext, uint8_t mac[16], const uint8_t key[32],
                               const uint8_t nonce[24], const uint8_t *ad, int64_t adSize,
                               const uint8_t *plaintext, int64_t size) {
  if (!lesma_size_ok(adSize) || !lesma_size_ok(size)) {
    return -1;
  }
  crypto_aead_lock(ciphertext, mac, key, nonce, ad, (size_t)adSize, plaintext, (size_t)size);
  return 0;
}

int32_t lesma_crypto_aead_open(uint8_t *plaintext, const uint8_t mac[16], const uint8_t key[32],
                               const uint8_t nonce[24], const uint8_t *ad, int64_t adSize,
                               const uint8_t *ciphertext, int64_t size) {
  if (!lesma_size_ok(adSize) || !lesma_size_ok(size)) {
    return -1;
  }
  /* Writes nothing to plaintext unless the MAC checks out. */
  return crypto_aead_unlock(plaintext, mac, key, nonce, ad, (size_t)adSize, ciphertext,
                            (size_t)size);
}

int32_t lesma_crypto_blake2b(uint8_t *hash, int64_t hashSize, const uint8_t *key, int64_t keySize,
                             const uint8_t *message, int64_t size) {
  if (hashSize < 1 || hashSize > 64 || keySize < 0 || keySize > 64 || !lesma_size_ok(size)) {
    return -1;
  }
  crypto_blake2b_keyed(hash, (size_t)hashSize, key, (size_t)keySize, message, (size_t)size);
  return 0;
}

int32_t lesma_crypto_argon2id(uint8_t *hash, int64_t hashSize, const uint8_t *password,
                              int64_t passwordSize, const uint8_t *salt, int64_t saltSize,
                              const uint8_t *key, int64_t keySize, const uint8_t *ad,
                              int64_t adSize, int64_t memoryKiB, int64_t passes, int64_t lanes) {
  /* RFC 9106's bounds, with memory capped at 4 GiB and lanes at 2^16 - 1. */
  if (hashSize < 4 || hashSize > 1024 || passwordSize < 0 || passwordSize > 0xffffffffLL ||
      saltSize < 8 || saltSize > 0xffffffffLL || keySize < 0 || keySize > 0xffffffffLL ||
      adSize < 0 || adSize > 0xffffffffLL || lanes < 1 || lanes > 0xffff || passes < 1 ||
      passes > 0xffffffffLL || memoryKiB < 8 * lanes || memoryKiB > 4194304) {
    return -1;
  }
  /* Monocypher's blocks are Argon2's 1 KiB blocks. */
  void *workArea = malloc((size_t)memoryKiB * 1024U);
  if (workArea == NULL) {
    return -2;
  }
  crypto_argon2_config config = {CRYPTO_ARGON2_ID, (uint32_t)memoryKiB, (uint32_t)passes,
                                 (uint32_t)lanes};
  crypto_argon2_inputs inputs = {password, salt, (uint32_t)passwordSize, (uint32_t)saltSize};
  crypto_argon2_extras extras = {key, ad, (uint32_t)keySize, (uint32_t)adSize};
  crypto_argon2(hash, (uint32_t)hashSize, workArea, config, inputs, extras);
  crypto_wipe(workArea, (size_t)memoryKiB * 1024U);
  free(workArea);
  return 0;
}

int32_t lesma_crypto_x25519_public_key(uint8_t publicKey[32], const uint8_t secretKey[32]) {
  crypto_x25519_public_key(publicKey, secretKey);
  return 0;
}

int32_t lesma_crypto_x25519(uint8_t shared[32], const uint8_t secretKey[32],
                            const uint8_t publicKey[32]) {
  static const uint8_t ZERO[32] = {0};
  crypto_x25519(shared, secretKey, publicKey);
  /* An all-zero result means a low-order public key: refuse it (RFC 7748, section 6.1). The
   * comparison takes the same time whatever the result. */
  if (crypto_verify32(shared, ZERO) == 0) {
    crypto_wipe(shared, 32);
    return -1;
  }
  return 0;
}

int32_t lesma_crypto_ed25519_public_key(uint8_t publicKey[32], const uint8_t seed[32]) {
  uint8_t seedCopy[32];
  uint8_t secretKey[64];
  for (int i = 0; i < 32; ++i) {
    seedCopy[i] = seed[i];
  }
  /* Wipes seedCopy. */
  crypto_ed25519_key_pair(secretKey, publicKey, seedCopy);
  crypto_wipe(secretKey, sizeof secretKey);
  return 0;
}

int32_t lesma_crypto_ed25519_sign(uint8_t signature[64], const uint8_t seed[32],
                                  const uint8_t *message, int64_t size) {
  if (!lesma_size_ok(size)) {
    return -1;
  }
  uint8_t seedCopy[32];
  uint8_t secretKey[64];
  uint8_t publicKey[32];
  for (int i = 0; i < 32; ++i) {
    seedCopy[i] = seed[i];
  }
  crypto_ed25519_key_pair(secretKey, publicKey, seedCopy);
  crypto_ed25519_sign(signature, secretKey, message, (size_t)size);
  crypto_wipe(secretKey, sizeof secretKey);
  return 0;
}

int32_t lesma_crypto_ed25519_verify(const uint8_t signature[64], const uint8_t publicKey[32],
                                    const uint8_t *message, int64_t size) {
  if (!lesma_size_ok(size)) {
    return -1;
  }
  return crypto_ed25519_check(signature, publicKey, message, (size_t)size);
}
