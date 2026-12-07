/*
 * The mlkem-native half of liblesma_crypto.a (see lesma_crypto.h): ML-KEM-768 (FIPS 203) and the
 * X-Wing hybrid KEM (draft-connolly-cfrg-xwing-kem), compiled as one unit with mlkem-native's
 * portable C code, whose own functions stay static.
 */
#define MLK_CONFIG_PARAMETER_SET 768
#define MLK_CONFIG_NAMESPACE_PREFIX lesma_mlkem768
#define MLK_CONFIG_INTERNAL_API_QUALIFIER static
#define MLK_CONFIG_EXTERNAL_API_QUALIFIER static
/* Randomness comes from the caller (the Lesma side reads the operating system's source). */
#define MLK_CONFIG_NO_RANDOMIZED_API

#include "lesma_crypto.h"

#include "mlkem_native.h"
#include "mlkem_native.c"
#include "monocypher.h"

enum {
  LESMA_MLKEM768_SK = 2400,
  LESMA_MLKEM768_PK = 1184,
  LESMA_MLKEM768_CT = 1088,
  LESMA_XWING_PK = 1216,
  LESMA_XWING_CT = 1120,
};

int32_t lesma_crypto_mlkem768_public_key(uint8_t publicKey[1184], const uint8_t seed[64]) {
  uint8_t secretKey[LESMA_MLKEM768_SK];
  int const status = lesma_mlkem768_keypair_derand(publicKey, secretKey, seed);
  crypto_wipe(secretKey, sizeof secretKey);
  return status;
}

int32_t lesma_crypto_mlkem768_encapsulate(uint8_t ciphertext[1088], uint8_t shared[32],
                                          const uint8_t publicKey[1184], const uint8_t coins[32]) {
  /* Fails (MLK_ERR_INVALID_PK) for a public key that is not a valid encoding (FIPS 203, 7.2). */
  return lesma_mlkem768_enc_derand(ciphertext, shared, publicKey, coins);
}

int32_t lesma_crypto_mlkem768_decapsulate(uint8_t shared[32], const uint8_t ciphertext[1088],
                                          const uint8_t seed[64]) {
  uint8_t publicKey[LESMA_MLKEM768_PK];
  uint8_t secretKey[LESMA_MLKEM768_SK];
  int status = lesma_mlkem768_keypair_derand(publicKey, secretKey, seed);
  if (status == 0) {
    /* Implicit rejection: a tampered ciphertext gives an unrelated secret, not an error. */
    status = lesma_mlkem768_dec(shared, ciphertext, secretKey);
  }
  crypto_wipe(secretKey, sizeof secretKey);
  return status;
}

/* X-Wing (draft-connolly-cfrg-xwing-kem-11, section 5): the 32-byte seed expands with SHAKE256 to
 * the ML-KEM-768 seed (d || z) and the X25519 secret key. */
static int lesma_xwing_expand(const uint8_t seed[32], uint8_t mlkemPublic[1184],
                              uint8_t mlkemSecret[2400], uint8_t x25519Secret[32],
                              uint8_t x25519Public[32]) {
  uint8_t expanded[96];
  lesma_mlkem768_shake256(expanded, sizeof expanded, seed, 32);
  int const status = lesma_mlkem768_keypair_derand(mlkemPublic, mlkemSecret, expanded);
  for (int i = 0; i < 32; ++i) {
    x25519Secret[i] = expanded[64 + i];
  }
  crypto_x25519_public_key(x25519Public, x25519Secret);
  crypto_wipe(expanded, sizeof expanded);
  return status;
}

/* SHA3-256(ss_M || ss_X || ct_X || pk_X || "\.//^\"). */
static void lesma_xwing_combine(uint8_t shared[32], const uint8_t mlkemShared[32],
                                const uint8_t x25519Shared[32], const uint8_t x25519Ciphertext[32],
                                const uint8_t x25519Public[32]) {
  static const uint8_t LABEL[6] = {0x5c, 0x2e, 0x2f, 0x2f, 0x5e, 0x5c};
  uint8_t input[134];
  for (int i = 0; i < 32; ++i) {
    input[i] = mlkemShared[i];
    input[32 + i] = x25519Shared[i];
    input[64 + i] = x25519Ciphertext[i];
    input[96 + i] = x25519Public[i];
  }
  for (int i = 0; i < 6; ++i) {
    input[128 + i] = LABEL[i];
  }
  lesma_mlkem768_sha3_256(shared, input, sizeof input);
  crypto_wipe(input, sizeof input);
}

int32_t lesma_crypto_xwing_public_key(uint8_t publicKey[1216], const uint8_t seed[32]) {
  uint8_t mlkemSecret[LESMA_MLKEM768_SK];
  uint8_t x25519Secret[32];
  int const status =
      lesma_xwing_expand(seed, publicKey, mlkemSecret, x25519Secret, publicKey + LESMA_MLKEM768_PK);
  crypto_wipe(mlkemSecret, sizeof mlkemSecret);
  crypto_wipe(x25519Secret, sizeof x25519Secret);
  return status;
}

int32_t lesma_crypto_xwing_encapsulate(uint8_t ciphertext[1120], uint8_t shared[32],
                                       const uint8_t publicKey[1216], const uint8_t coins[64]) {
  const uint8_t *x25519Public = publicKey + LESMA_MLKEM768_PK;
  uint8_t *x25519Ciphertext = ciphertext + LESMA_MLKEM768_CT;
  uint8_t mlkemShared[32];
  uint8_t x25519Shared[32];
  int const status = lesma_mlkem768_enc_derand(ciphertext, mlkemShared, publicKey, coins);
  if (status != 0) {
    return status;
  }
  /* The ephemeral X25519 key is coins[32..64]; ct_X is its public key. */
  crypto_x25519_public_key(x25519Ciphertext, coins + 32);
  crypto_x25519(x25519Shared, coins + 32, x25519Public);
  lesma_xwing_combine(shared, mlkemShared, x25519Shared, x25519Ciphertext, x25519Public);
  crypto_wipe(mlkemShared, sizeof mlkemShared);
  crypto_wipe(x25519Shared, sizeof x25519Shared);
  return 0;
}

int32_t lesma_crypto_xwing_decapsulate(uint8_t shared[32], const uint8_t ciphertext[1120],
                                       const uint8_t seed[32]) {
  uint8_t mlkemPublic[LESMA_MLKEM768_PK];
  uint8_t mlkemSecret[LESMA_MLKEM768_SK];
  uint8_t x25519Secret[32];
  uint8_t x25519Public[32];
  uint8_t mlkemShared[32];
  uint8_t x25519Shared[32];
  int status = lesma_xwing_expand(seed, mlkemPublic, mlkemSecret, x25519Secret, x25519Public);
  if (status == 0) {
    status = lesma_mlkem768_dec(mlkemShared, ciphertext, mlkemSecret);
  }
  if (status == 0) {
    const uint8_t *x25519Ciphertext = ciphertext + LESMA_MLKEM768_CT;
    crypto_x25519(x25519Shared, x25519Secret, x25519Ciphertext);
    lesma_xwing_combine(shared, mlkemShared, x25519Shared, x25519Ciphertext, x25519Public);
  }
  crypto_wipe(mlkemSecret, sizeof mlkemSecret);
  crypto_wipe(x25519Secret, sizeof x25519Secret);
  crypto_wipe(mlkemShared, sizeof mlkemShared);
  crypto_wipe(x25519Shared, sizeof x25519Shared);
  return status;
}
