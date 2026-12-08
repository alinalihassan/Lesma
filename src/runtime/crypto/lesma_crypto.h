/*
 * The C side of Lesma's `crypto` module (src/stdlib/crypto.les): thin wrappers over vetted
 * libraries (third_party/: Monocypher, mlkem-native, mldsa-native), compiled into
 * liblesma_crypto.a, which the compiler carries inside its executable (Common/EmbeddedRuntime.h)
 * and the WebAssembly runtime carries for wasm programs.
 *
 * Every function takes byte pointers and 64-bit lengths and returns 0 on success, so Lesma
 * declares each one with `*int8`, `int` and `-> int32`. Secret keys are seeds (32 bytes; 64 for
 * ML-KEM), from which the expanded keys are derived on each call and wiped afterwards. No function
 * draws randomness: the Lesma side passes in bytes from the operating system's secure source.
 */
#ifndef LESMA_CRYPTO_H
#define LESMA_CRYPTO_H

#include <stdint.h>

/* Monocypher: XChaCha20-Poly1305, BLAKE2b, Argon2id, X25519, Ed25519. */
int32_t lesma_crypto_wipe(uint8_t *data, int64_t size);
int32_t lesma_crypto_aead_seal(uint8_t *ciphertext, uint8_t mac[16], const uint8_t key[32],
                               const uint8_t nonce[24], const uint8_t *ad, int64_t adSize,
                               const uint8_t *plaintext, int64_t size);
int32_t lesma_crypto_aead_open(uint8_t *plaintext, const uint8_t mac[16], const uint8_t key[32],
                               const uint8_t nonce[24], const uint8_t *ad, int64_t adSize,
                               const uint8_t *ciphertext, int64_t size);
int32_t lesma_crypto_blake2b(uint8_t *hash, int64_t hashSize, const uint8_t *key, int64_t keySize,
                             const uint8_t *message, int64_t size);
int32_t lesma_crypto_argon2id(uint8_t *hash, int64_t hashSize, const uint8_t *password,
                              int64_t passwordSize, const uint8_t *salt, int64_t saltSize,
                              const uint8_t *key, int64_t keySize, const uint8_t *ad,
                              int64_t adSize, int64_t memoryKiB, int64_t passes, int64_t lanes);
int32_t lesma_crypto_x25519_public_key(uint8_t publicKey[32], const uint8_t secretKey[32]);
int32_t lesma_crypto_x25519(uint8_t shared[32], const uint8_t secretKey[32],
                            const uint8_t publicKey[32]);
int32_t lesma_crypto_ed25519_public_key(uint8_t publicKey[32], const uint8_t seed[32]);
int32_t lesma_crypto_ed25519_sign(uint8_t signature[64], const uint8_t seed[32],
                                  const uint8_t *message, int64_t size);
int32_t lesma_crypto_ed25519_verify(const uint8_t signature[64], const uint8_t publicKey[32],
                                    const uint8_t *message, int64_t size);

/* mlkem-native: ML-KEM-768 (FIPS 203), with 64-byte seed (d || z) decapsulation keys, and the
 * X-Wing hybrid KEM (X25519 + ML-KEM-768, draft-connolly-cfrg-xwing-kem). */
int32_t lesma_crypto_mlkem768_public_key(uint8_t publicKey[1184], const uint8_t seed[64]);
int32_t lesma_crypto_mlkem768_encapsulate(uint8_t ciphertext[1088], uint8_t shared[32],
                                          const uint8_t publicKey[1184], const uint8_t coins[32]);
int32_t lesma_crypto_mlkem768_decapsulate(uint8_t shared[32], const uint8_t ciphertext[1088],
                                          const uint8_t seed[64]);
int32_t lesma_crypto_xwing_public_key(uint8_t publicKey[1216], const uint8_t seed[32]);
int32_t lesma_crypto_xwing_encapsulate(uint8_t ciphertext[1120], uint8_t shared[32],
                                       const uint8_t publicKey[1216], const uint8_t coins[64]);
int32_t lesma_crypto_xwing_decapsulate(uint8_t shared[32], const uint8_t ciphertext[1120],
                                       const uint8_t seed[32]);

/* mldsa-native: ML-DSA-65 (FIPS 204), pure (not pre-hashed), with 32-byte seed secret keys. */
int32_t lesma_crypto_mldsa65_public_key(uint8_t publicKey[1952], const uint8_t seed[32]);
int32_t lesma_crypto_mldsa65_sign(uint8_t signature[3309], const uint8_t *message, int64_t size,
                                  const uint8_t *context, int64_t contextSize,
                                  const uint8_t seed[32], const uint8_t randomness[32]);
int32_t lesma_crypto_mldsa65_verify(const uint8_t *signature, int64_t signatureSize,
                                    const uint8_t *message, int64_t size, const uint8_t *context,
                                    int64_t contextSize, const uint8_t publicKey[1952]);

#endif
