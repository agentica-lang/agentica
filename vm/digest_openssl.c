/*
 * The digest adapter over OpenSSL's EVP interface (digests, HMAC, Triple DES
 * CBC, AES-256-GCM, CMAC, PBKDF2, scrypt and RSA-OAEP with a PEM public key,
 * read by OSSL_DECODER), RAND_bytes, CRYPTO_memcmp and
 * OPENSSL_cleanse, the same library that tls_openssl.c links (system OpenSSL 3
 * or the vendored one). Adapter layer, behind digest.h. Design:
 * docs/vm/15-layers.md §15.1.
 */
#include "digest.h"

#include <openssl/core_names.h>
#include <openssl/bn.h>
#include <openssl/crypto.h>
#include <openssl/decoder.h>
#include <openssl/ec.h>
#include <openssl/encoder.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/param_build.h>
#include <openssl/params.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#if OPENSSL_VERSION_NUMBER < 0x30000000L || defined(LIBRESSL_VERSION_NUMBER)
#error "the VM needs OpenSSL 3.0 or newer (LibreSSL is not supported): install the OpenSSL 3 development files or build with AGENTICA_OPENSSL=vendored"
#endif

struct agc_sha256_stream {
  EVP_MD_CTX *ctx;
};

static bool digest_ready(void) {
  /* The same init as the TLS adapter: no openssl.cnf (a system build would otherwise read it on first use) and no
     atexit cleanup, which could run while another scheduler still hashes. After the first call it is a cheap check. */
  if (OPENSSL_init_crypto(OPENSSL_INIT_NO_LOAD_CONFIG | OPENSSL_INIT_NO_ATEXIT, NULL) != 1) {
    ERR_clear_error();
    return false;
  }
  return true;
}

/* EVP_Digest writes at most EVP_MAX_MD_SIZE bytes, so out never overflows. */
_Static_assert(EVP_MAX_MD_SIZE <= AGC_DIGEST_MAX_BYTES, "AGC_DIGEST_MAX_BYTES must hold any EVP digest");

/* The method of a kind. The switch has no default, so -Wswitch flags a new kind that is not added here. */
static const EVP_MD *digest_method(agc_digest_kind kind) {
  switch (kind) {
    case AGC_DIGEST_MD5: return EVP_md5();
    case AGC_DIGEST_SHA1: return EVP_sha1();
    case AGC_DIGEST_SHA256: return EVP_sha256();
    case AGC_DIGEST_SHA512: return EVP_sha512();
  }
  return NULL;
}

size_t agc_digest(agc_digest_kind kind, const unsigned char *data, size_t n, unsigned char out[AGC_DIGEST_MAX_BYTES]) {
  static const unsigned char none = 0;
  /* The default provider has all four, MD5 and SHA-1 included (the legacy provider, which no-legacy leaves out of the
     vendored build, holds only older hashes such as MD4). A FIPS-only system OpenSSL has no MD5 or SHA-1: the fetch
     inside EVP_Digest fails and the call returns 0. */
  const EVP_MD *md = digest_method(kind);
  unsigned int len = 0;
  bool done = md && digest_ready() && EVP_Digest(n ? data : &none, n, out, &len, md, NULL) == 1 && len > 0;
  /* A failure leaves errors in this thread's OpenSSL queue; drop them so a later TLS call on it reads only its own. */
  if (!done) ERR_clear_error();
  return done ? len : 0;
}

size_t agc_hmac(agc_digest_kind kind, const unsigned char *key, size_t key_n, const unsigned char *data, size_t n,
                unsigned char out[AGC_DIGEST_MAX_BYTES]) {
  static const unsigned char none = 0;
  const EVP_MD *md = digest_method(kind);
  bool done = md && digest_ready();
  /* The HMAC provider hands the key length to HMAC_Init_ex as an int, and a Bytes key has no size cap, so a key of
     2^31 bytes or more would fail or be cut. RFC 2104 hashes a key longer than the block first and MACs with the
     digest, so doing that here gives the same MAC for every length and keeps the length OpenSSL sees small. */
  unsigned char short_key[EVP_MAX_MD_SIZE];
  bool hashed = false;
  if (done && key_n > (size_t)EVP_MD_get_block_size(md)) {
    unsigned int short_n = 0;
    done = EVP_Digest(key, key_n, short_key, &short_n, md, NULL) == 1 && short_n > 0;
    key = short_key;
    key_n = short_n;
    hashed = true;
  }
  size_t len = 0;
  /* EVP_Q_mac does the fetch, init and final in one call. Its key goes to EVP_MAC_init, which reads a NULL key as
     "keep the key already set", so an empty key is passed as a pointer to no bytes, never as NULL. */
  done = done &&
         EVP_Q_mac(NULL, "HMAC", NULL, EVP_MD_get0_name(md), NULL, key_n ? key : &none, key_n, n ? data : &none, n,
                   out, AGC_DIGEST_MAX_BYTES, &len) != NULL &&
         len > 0;
  /* The digest of the key is as secret as the key. */
  if (hashed) OPENSSL_cleanse(short_key, sizeof short_key);
  if (!done) ERR_clear_error();
  return done ? len : 0;
}

agc_sha256_stream *agc_sha256_begin(void) {
  if (!digest_ready()) return NULL;
  agc_sha256_stream *stream = malloc(sizeof *stream);
  if (!stream) {
    ERR_clear_error();
    return NULL;
  }
  stream->ctx = EVP_MD_CTX_new();
  if (!stream->ctx || EVP_DigestInit_ex(stream->ctx, EVP_sha256(), NULL) != 1) {
    EVP_MD_CTX_free(stream->ctx);
    free(stream);
    ERR_clear_error();
    return NULL;
  }
  return stream;
}

bool agc_sha256_update(agc_sha256_stream *stream, const unsigned char *data, size_t n) {
  /* The file hash never feeds an empty chunk, but an empty update is defined to succeed. */
  if (!stream || (n && !data)) return false;
  if (n == 0) return true;
  if (EVP_DigestUpdate(stream->ctx, data, n) != 1) {
    ERR_clear_error();
    return false;
  }
  return true;
}

bool agc_sha256_final(agc_sha256_stream *stream, unsigned char out[AGC_SHA256_BYTES]) {
  unsigned int len = 0;
  if (!stream || EVP_DigestFinal_ex(stream->ctx, out, &len) != 1 || len != AGC_SHA256_BYTES) {
    ERR_clear_error();
    return false;
  }
  return true;
}

void agc_sha256_free(agc_sha256_stream *stream) {
  if (!stream) return;
  EVP_MD_CTX_free(stream->ctx);
  free(stream);
}

bool agc_secure_random(unsigned char *out, size_t n) {
  if (n == 0) return true;
  /* RAND_bytes takes an int count; it returns 1 only when every byte came from a seeded generator (0 or -1 else). */
  bool done = n <= INT_MAX && digest_ready() && RAND_bytes(out, (int)n) == 1;
  if (!done) ERR_clear_error();
  return done;
}

bool agc_secure_equal(const unsigned char *a, const unsigned char *b, size_t n) {
  /* CRYPTO_memcmp gives 0 for equal bytes and nonzero otherwise, not an order; it reads all n bytes of both. */
  return n == 0 || CRYPTO_memcmp(a, b, n) == 0;
}

/* The 24-byte DES-EDE3 key of a 16- or 24-byte key into out: a two-key key K1 K2 runs as K1 K2 K1 (NIST SP 800-67
   keying option 2). False for any other length, and out is then not written. */
static bool des_ede3_key(const unsigned char *key, size_t key_n, unsigned char out[24]) {
  if (key_n != 16 && key_n != 24) return false;
  memcpy(out, key, key_n);
  if (key_n == 16) memcpy(out + 16, key, 8);
  return true;
}

/* EVP_CipherUpdate takes an int length and a Bytes value has no size cap, so the data goes in chunks of at most this
   many bytes: a multiple of the block, well below INT_MAX. CBC carries its state from one update to the next. */
#define CIPHER_CHUNK ((size_t)1 << 30)
_Static_assert(CIPHER_CHUNK % AGC_DES_BLOCK_BYTES == 0 && CIPHER_CHUNK <= INT_MAX, "CIPHER_CHUNK must be whole blocks");

/* Feeds the n bytes at in to ctx in chunks of CIPHER_CHUNK, writing as many bytes at out, and returns true when every
   update wrote what it read. A NULL out makes the bytes GCM's authenticated data, which writes nothing. */
static bool cipher_update(EVP_CIPHER_CTX *ctx, unsigned char *out, const unsigned char *in, size_t n) {
  bool done = true;
  for (size_t at = 0; done && at < n;) {
    size_t chunk = n - at < CIPHER_CHUNK ? n - at : CIPHER_CHUNK;
    int got = 0;
    done = EVP_CipherUpdate(ctx, out ? out + at : NULL, &got, in + at, (int)chunk) == 1 &&
           (!out || (size_t)got == chunk);
    at += chunk;
  }
  return done;
}

bool agc_des_ede3_cbc(bool encrypt, const unsigned char *key, size_t key_n, const unsigned char *iv,
                      const unsigned char *data, size_t n, unsigned char *out) {
  unsigned char full_key[24];
  if (n % AGC_DES_BLOCK_BYTES != 0 || !des_ede3_key(key, key_n, full_key)) return false;
  /* DES-EDE3-CBC is in the default provider; no-legacy, which the vendored build sets, drops only single DES. */
  EVP_CIPHER_CTX *ctx = digest_ready() ? EVP_CIPHER_CTX_new() : NULL;
  /* Padding off: the caller passes whole blocks, so every update writes as many bytes as it reads and the final
     writes none. */
  bool done = ctx && EVP_CipherInit_ex2(ctx, EVP_des_ede3_cbc(), full_key, iv, encrypt ? 1 : 0, NULL) == 1 &&
              EVP_CIPHER_CTX_set_padding(ctx, 0) == 1;
  OPENSSL_cleanse(full_key, sizeof full_key);
  done = done && cipher_update(ctx, out, data, n);
  unsigned char last[AGC_DES_BLOCK_BYTES];
  int tail = 0;
  done = done && EVP_CipherFinal_ex(ctx, last, &tail) == 1 && tail == 0;
  /* EVP_CIPHER_CTX_free wipes the key schedule it holds. */
  EVP_CIPHER_CTX_free(ctx);
  if (!done) ERR_clear_error();
  return done;
}

size_t agc_cmac(agc_cmac_cipher cipher, const unsigned char *key, size_t key_n, const unsigned char *data, size_t n,
                unsigned char out[AGC_CMAC_MAX_BYTES]) {
  static const unsigned char none = 0;
  unsigned char full_key[24];
  const char *name = NULL;
  /* The switch has no default, so -Wswitch flags a new cipher that is not added here. */
  switch (cipher) {
    case AGC_CMAC_AES:
      name = key_n == 16 ? "AES-128-CBC" : key_n == 24 ? "AES-192-CBC" : key_n == 32 ? "AES-256-CBC" : NULL;
      break;
    case AGC_CMAC_DES_EDE3:
      if (des_ede3_key(key, key_n, full_key)) {
        name = "DES-EDE3-CBC";
        key = full_key;
        key_n = sizeof full_key;
      }
      break;
  }
  if (!name) return 0;
  size_t len = 0;
  /* EVP_Q_mac fetches the CMAC, sets the cipher (the CMAC provider's settable parameter is OSSL_MAC_PARAM_CIPHER), and
     runs init, update and final. It takes size_t lengths throughout, and the key length is checked above. */
  bool done = digest_ready() &&
              EVP_Q_mac(NULL, "CMAC", NULL, name, NULL, key, key_n, n ? data : &none, n, out, AGC_CMAC_MAX_BYTES,
                        &len) != NULL &&
              len > 0;
  if (key == full_key) OPENSSL_cleanse(full_key, sizeof full_key);
  if (!done) ERR_clear_error();
  return done ? len : 0;
}

/* GCM is a stream mode: each update writes as many bytes as it reads, so any chunk size works (cipher_update). */
agc_aead_status agc_aes_256_gcm(bool encrypt, const unsigned char *key, const unsigned char *iv,
                                const unsigned char *aad, size_t aad_n, const unsigned char *data, size_t n,
                                unsigned char *out, unsigned char tag[AGC_GCM_TAG_BYTES]) {
  if ((uint64_t)n > AGC_GCM_MAX_BYTES) {
    if (n) OPENSSL_cleanse(out, n);
    return AGC_AEAD_FAILED;
  }
  EVP_CIPHER_CTX *ctx = digest_ready() ? EVP_CIPHER_CTX_new() : NULL;
  /* The GCM IV length is 12 bytes unless set otherwise, the size the caller checked. */
  bool done = ctx && EVP_CipherInit_ex2(ctx, EVP_aes_256_gcm(), key, iv, encrypt ? 1 : 0, NULL) == 1;
  /* The authenticated data goes first, with a NULL output; GCM takes it in as many updates as it comes in. An empty
     data runs no update, so its NULL out never reaches EVP_CipherUpdate. */
  done = done && cipher_update(ctx, NULL, aad, aad_n) && cipher_update(ctx, out, data, n);
  if (!encrypt) done = done && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, AGC_GCM_TAG_BYTES, tag) == 1;
  agc_aead_status status = done ? AGC_AEAD_DONE : AGC_AEAD_FAILED;
  unsigned char last[16];
  int tail = 0;
  /* GCM writes nothing at the end. A decrypt's final compares the tag, so its failure after every step before it
     passed is a wrong tag (or key, IV, data or authenticated data), not a broken library. */
  if (done && (EVP_CipherFinal_ex(ctx, last, &tail) != 1 || tail != 0))
    status = encrypt ? AGC_AEAD_FAILED : AGC_AEAD_BAD_TAG;
  if (status == AGC_AEAD_DONE && encrypt &&
      EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, AGC_GCM_TAG_BYTES, tag) != 1)
    status = AGC_AEAD_FAILED;
  /* EVP_CIPHER_CTX_free wipes the key schedule it holds. */
  EVP_CIPHER_CTX_free(ctx);
  if (status != AGC_AEAD_DONE) {
    /* The plaintext of a decrypt is written before the tag is checked: it must not outlive a wrong tag. */
    if (n) OPENSSL_cleanse(out, n);
    ERR_clear_error();
  }
  return status;
}

/* Runs the KDF named name with params into the out_n bytes at out. The KDF context copies the password and wipes the
   copy when it is freed. */
static bool kdf_derive(const char *name, const OSSL_PARAM *params, unsigned char *out, size_t out_n) {
  EVP_KDF *kdf = digest_ready() ? EVP_KDF_fetch(NULL, name, NULL) : NULL;
  EVP_KDF_CTX *ctx = kdf ? EVP_KDF_CTX_new(kdf) : NULL;
  bool done = ctx && EVP_KDF_derive(ctx, out, out_n, params) == 1;
  EVP_KDF_CTX_free(ctx);
  EVP_KDF_free(kdf);
  if (!done) {
    OPENSSL_cleanse(out, out_n);
    ERR_clear_error();
  }
  return done;
}

/* An octet-string parameter of n bytes at data. A KDF reads a NULL buffer as no value, so an empty one points at a
   byte it does not read. */
static OSSL_PARAM octets(const char *key, const unsigned char *data, size_t n) {
  static unsigned char none = 0;
  return OSSL_PARAM_construct_octet_string(key, n ? (void *)data : &none, n);
}

bool agc_pbkdf2_hmac_sha256(const unsigned char *password, size_t password_n, const unsigned char *salt,
                            size_t salt_n, uint64_t iterations, unsigned char *out, size_t out_n) {
  /* The PBKDF2 provider hands the password to HMAC and the salt to its own loop as int lengths. */
  if (out_n == 0) return false;
  if (iterations == 0 || password_n > INT_MAX || salt_n > INT_MAX) {
    OPENSSL_cleanse(out, out_n);
    return false;
  }
  char digest[] = "SHA256";
  /* pkcs5 = 1 turns off the SP 800-132 floors (a 16-byte salt, 1000 iterations, a 14-byte key) that a FIPS provider
     applies by default: RFC 8018 has none, and its own test vectors use 1 iteration and a 4-byte salt. */
  int pkcs5 = 1;
  OSSL_PARAM params[] = {
    octets(OSSL_KDF_PARAM_PASSWORD, password, password_n),
    octets(OSSL_KDF_PARAM_SALT, salt, salt_n),
    OSSL_PARAM_construct_uint64(OSSL_KDF_PARAM_ITER, &iterations),
    OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, digest, 0),
    OSSL_PARAM_construct_int(OSSL_KDF_PARAM_PKCS5, &pkcs5),
    OSSL_PARAM_construct_end(),
  };
  return kdf_derive(OSSL_KDF_NAME_PBKDF2, params, out, out_n);
}

bool agc_scrypt(const unsigned char *password, size_t password_n, const unsigned char *salt, size_t salt_n, uint64_t n,
                uint64_t r, uint64_t p, uint64_t max_memory, unsigned char *out, size_t out_n) {
  /* scrypt runs PBKDF2-HMAC-SHA256 over the password and the salt with int lengths. It checks n, r, p and the memory
     against max_memory itself. */
  if (out_n == 0) return false;
  if (password_n > INT_MAX || salt_n > INT_MAX) {
    OPENSSL_cleanse(out, out_n);
    return false;
  }
  OSSL_PARAM params[] = {
    octets(OSSL_KDF_PARAM_PASSWORD, password, password_n),
    octets(OSSL_KDF_PARAM_SALT, salt, salt_n),
    OSSL_PARAM_construct_uint64(OSSL_KDF_PARAM_SCRYPT_N, &n),
    OSSL_PARAM_construct_uint64(OSSL_KDF_PARAM_SCRYPT_R, &r),
    OSSL_PARAM_construct_uint64(OSSL_KDF_PARAM_SCRYPT_P, &p),
    OSSL_PARAM_construct_uint64(OSSL_KDF_PARAM_SCRYPT_MAXMEM, &max_memory),
    OSSL_PARAM_construct_end(),
  };
  return kdf_derive(OSSL_KDF_NAME_SCRYPT, params, out, out_n);
}

/* The PEM passphrase callback of the key decoder: it gives none, so an encrypted PEM fails instead of OpenSSL asking
   for a passphrase on the terminal. */
static int no_passphrase(char *buf, int size, int rwflag, void *u) {
  (void)buf, (void)size, (void)rwflag, (void)u;
  return -1;
}

/* The key of the first PEM block in the n bytes at pem, or NULL. selection picks EVP_PKEY_PUBLIC_KEY or
   EVP_PKEY_KEYPAIR; encrypted PEMs fail via no_passphrase. */
static EVP_PKEY *key_from_pem(const char *pem, size_t n, int selection) {
  EVP_PKEY *pkey = NULL;
  OSSL_DECODER_CTX *ctx = OSSL_DECODER_CTX_new_for_pkey(&pkey, "PEM", NULL, NULL, selection, NULL, NULL);
  const unsigned char *at = (const unsigned char *)pem;
  size_t left = n;
  if (!ctx || OSSL_DECODER_CTX_set_pem_password_cb(ctx, no_passphrase, NULL) != 1 ||
      OSSL_DECODER_from_data(ctx, &at, &left) != 1) {
    /* A failed decode leaves pkey NULL, but free it anyway in case a decoder set it before failing. */
    EVP_PKEY_free(pkey);
    pkey = NULL;
  }
  OSSL_DECODER_CTX_free(ctx);
  return pkey;
}

/* The most bits of a public exponent: OpenSSL's own cap for moduli above 3072 bits (OPENSSL_RSA_MAX_PUBEXP_BITS).
   Below that size OpenSSL takes any exponent under the modulus, and a 3071-bit exponent makes one encryption cost
   about as much as a private-key operation; real keys use 65537. */
#define RSA_MAX_EXPONENT_BITS 64

/* Checks the RSA key's numbers before any work: an odd modulus (Montgomery multiplication needs one, and OpenSSL's
   public operation fails on an even one) and an odd exponent from 3 to RSA_MAX_EXPONENT_BITS bits, which also keeps
   it under the modulus of at least 43 bytes. AGC_RSA_DONE when the key is usable, AGC_RSA_BAD_KEY when it is not,
   AGC_RSA_FAILED when OpenSSL cannot give the numbers. */
static agc_rsa_status rsa_key_numbers(const EVP_PKEY *pkey) {
  BIGNUM *n = NULL, *e = NULL;
  agc_rsa_status status = AGC_RSA_FAILED;
  if (EVP_PKEY_get_bn_param(pkey, OSSL_PKEY_PARAM_RSA_N, &n) == 1 &&
      EVP_PKEY_get_bn_param(pkey, OSSL_PKEY_PARAM_RSA_E, &e) == 1) {
    bool usable = BN_is_odd(n) && BN_is_odd(e) && !BN_is_one(e) && BN_num_bits(e) <= RSA_MAX_EXPONENT_BITS;
    status = usable ? AGC_RSA_DONE : AGC_RSA_BAD_KEY;
  }
  BN_free(n);
  BN_free(e);
  return status;
}

agc_rsa_status agc_rsa_oaep_encrypt(const char *pem, size_t pem_n, const unsigned char *data, size_t n,
                                    unsigned char out[AGC_RSA_MAX_BYTES], size_t *len) {
  static const unsigned char none = 0;
  *len = 0;
  /* The decoder reads the text through a memory BIO, which takes an int length. */
  if (pem_n == 0 || pem_n > INT_MAX || !digest_ready()) return AGC_RSA_BAD_PEM;
  EVP_PKEY *pkey = key_from_pem(pem, pem_n, EVP_PKEY_PUBLIC_KEY);
  agc_rsa_status status = !pkey ? AGC_RSA_BAD_PEM : EVP_PKEY_is_a(pkey, "RSA") ? AGC_RSA_DONE : AGC_RSA_NOT_RSA;
  /* The key's size, the modulus in bytes, is the ciphertext's size. A key too small for the padding, or larger than
     OpenSSL encrypts with, is refused before any work, and out is never written past AGC_RSA_MAX_BYTES. */
  int size = status == AGC_RSA_DONE ? EVP_PKEY_get_size(pkey) : 0;
  if (status == AGC_RSA_DONE && (size <= AGC_RSA_OAEP_OVERHEAD || size > AGC_RSA_MAX_BYTES)) status = AGC_RSA_BAD_KEY;
  if (status == AGC_RSA_DONE) status = rsa_key_numbers(pkey);
  if (status == AGC_RSA_DONE && n > (size_t)size - AGC_RSA_OAEP_OVERHEAD) {
    *len = (size_t)size - AGC_RSA_OAEP_OVERHEAD;
    status = AGC_RSA_TOO_LONG;
  }
  EVP_PKEY_CTX *ctx = status == AGC_RSA_DONE ? EVP_PKEY_CTX_new_from_pkey(NULL, pkey, NULL) : NULL;
  if (status == AGC_RSA_DONE) {
    /* SHA-1 for both the label hash and MGF1 is OpenSSL's default for OAEP; it is set here so that never moves. The
       checks above cover every key OpenSSL's public operation refuses (size, modulus parity, exponent size), so a
       failure here is the library's own: no memory, or no random OAEP seed. */
    size_t got = AGC_RSA_MAX_BYTES;
    bool done = ctx && EVP_PKEY_encrypt_init(ctx) == 1 &&
                EVP_PKEY_CTX_set_rsa_padding(ctx, RSA_PKCS1_OAEP_PADDING) == 1 &&
                EVP_PKEY_CTX_set_rsa_oaep_md(ctx, EVP_sha1()) == 1 &&
                EVP_PKEY_CTX_set_rsa_mgf1_md(ctx, EVP_sha1()) == 1 &&
                EVP_PKEY_encrypt(ctx, out, &got, n ? data : &none, n) == 1 && got == (size_t)size;
    if (done) *len = got;
    else status = AGC_RSA_FAILED;
  }
  EVP_PKEY_CTX_free(ctx);
  EVP_PKEY_free(pkey);
  ERR_clear_error();
  return status;
}

void agc_wipe(void *data, size_t n) {
  if (n) OPENSSL_cleanse(data, n);
}

static bool detect_pkey_kind(const EVP_PKEY *pkey, agc_pkey_kind *out_kind) {
  if (EVP_PKEY_is_a(pkey, "ED25519")) {
    *out_kind = AGC_PKEY_ED25519;
    return true;
  }
  if (EVP_PKEY_is_a(pkey, "X25519")) {
    *out_kind = AGC_PKEY_X25519;
    return true;
  }
  if (EVP_PKEY_is_a(pkey, "EC")) {
    *out_kind = AGC_PKEY_EC;
    return true;
  }
  if (EVP_PKEY_is_a(pkey, "RSA")) {
    *out_kind = AGC_PKEY_RSA;
    return true;
  }
  return false;
}

void agc_pkey_free(void *key) { EVP_PKEY_free((EVP_PKEY *)key); }

const char *agc_pkey_kind_name(agc_pkey_kind kind) {
  switch (kind) {
    case AGC_PKEY_ED25519: return "Ed25519";
    case AGC_PKEY_X25519: return "X25519";
    case AGC_PKEY_EC: return "EC";
    case AGC_PKEY_RSA: return "RSA";
  }
  return "unknown";
}

static bool rsa_size_ok(int bits) { return bits >= AGC_PKEY_RSA_MIN_BITS && bits <= AGC_PKEY_RSA_MAX_BITS; }

/* True when the CRT numbers of a private RSA key make one key: p, q, d, dp, dq and qi above 1, p * q = n (so two
   primes only), dp = d mod (p - 1), dq = d mod (q - 1), e * dp = 1 mod (p - 1), e * dq = 1 mod (q - 1) and qi * q = 1
   mod p. A product and a few reductions of numbers no longer than n, which take microseconds at 16384 bits, where
   EVP_PKEY_check's primality tests take seconds.
   Without it a key with p = 0 imports and every signature fails inside OpenSSL. */
static bool rsa_private_consistent(const EVP_PKEY *pkey) {
  static const char *const names[] = {OSSL_PKEY_PARAM_RSA_N,         OSSL_PKEY_PARAM_RSA_E,         OSSL_PKEY_PARAM_RSA_D,
                                      OSSL_PKEY_PARAM_RSA_FACTOR1,   OSSL_PKEY_PARAM_RSA_FACTOR2,
                                      OSSL_PKEY_PARAM_RSA_EXPONENT1, OSSL_PKEY_PARAM_RSA_EXPONENT2,
                                      OSSL_PKEY_PARAM_RSA_COEFFICIENT1};
  enum { N, E, D, P, Q, DP, DQ, QI, COUNT };
  BIGNUM *v[COUNT] = {NULL};
  BIGNUM *t = BN_secure_new(), *u = BN_secure_new();
  BN_CTX *ctx = BN_CTX_secure_new();
  bool ok = t && u && ctx;
  for (int k = 0; ok && k < COUNT; k++)
    ok = EVP_PKEY_get_bn_param(pkey, names[k], &v[k]) == 1 && (k == N || k == E || BN_cmp(v[k], BN_value_one()) > 0);
  ok = ok && BN_mul(t, v[P], v[Q], ctx) && BN_cmp(t, v[N]) == 0;
  ok = ok && BN_sub(u, v[P], BN_value_one()) && BN_mod(t, v[D], u, ctx) && BN_cmp(t, v[DP]) == 0 &&
       BN_mod_mul(t, v[E], v[DP], u, ctx) && BN_is_one(t);
  ok = ok && BN_sub(u, v[Q], BN_value_one()) && BN_mod(t, v[D], u, ctx) && BN_cmp(t, v[DQ]) == 0 &&
       BN_mod_mul(t, v[E], v[DQ], u, ctx) && BN_is_one(t);
  ok = ok && BN_mod_mul(t, v[QI], v[Q], v[P], ctx) && BN_is_one(t);
  for (int k = 0; k < COUNT; k++) BN_clear_free(v[k]);
  BN_clear_free(t);
  BN_clear_free(u);
  BN_CTX_free(ctx);
  return ok;
}

void *agc_pkey_generate(agc_pkey_kind kind, int rsa_bits) {
  if (!digest_ready()) return NULL;
  EVP_PKEY *pkey = NULL;
  if (kind == AGC_PKEY_ED25519) pkey = EVP_PKEY_Q_keygen(NULL, NULL, "ED25519");
  if (kind == AGC_PKEY_X25519) pkey = EVP_PKEY_Q_keygen(NULL, NULL, "X25519");
  if (kind == AGC_PKEY_EC) pkey = EVP_PKEY_Q_keygen(NULL, NULL, "EC", "P-256");
  if (kind == AGC_PKEY_RSA && rsa_size_ok(rsa_bits)) pkey = EVP_PKEY_Q_keygen(NULL, NULL, "RSA", (size_t)rsa_bits);
  if (!pkey) ERR_clear_error();
  return pkey;
}

static bool is_p256(const EVP_PKEY *pkey) {
  char group[32];
  return EVP_PKEY_get_group_name(pkey, group, sizeof group, NULL) == 1 && strcmp(group, "prime256v1") == 0;
}

/* OpenSSL's key check: an EC point on the curve and in its group, and a private scalar in range that matches it. */
static bool key_check(EVP_PKEY *pkey, bool has_private) {
  EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_from_pkey(NULL, pkey, NULL);
  bool ok = ctx && (has_private ? EVP_PKEY_check(ctx) : EVP_PKEY_public_check(ctx)) == 1;
  EVP_PKEY_CTX_free(ctx);
  return ok;
}

void *agc_pkey_from_raw(agc_pkey_kind kind, bool is_private, const unsigned char *key, size_t key_n) {
  const char *name = kind == AGC_PKEY_ED25519 ? "ED25519" : kind == AGC_PKEY_X25519 ? "X25519" : NULL;
  size_t want = kind == AGC_PKEY_X25519 ? AGC_X25519_KEY_BYTES : AGC_ED25519_KEY_BYTES;
  if (!name || key_n != want || !digest_ready()) return NULL;
  EVP_PKEY *pkey = is_private ? EVP_PKEY_new_raw_private_key_ex(NULL, name, NULL, key, key_n)
                              : EVP_PKEY_new_raw_public_key_ex(NULL, name, NULL, key, key_n);
  if (!pkey) ERR_clear_error();
  return pkey;
}

agc_pkey_pem_status agc_pkey_from_pem(const char *pem, size_t pem_n, void **out_key, agc_pkey_kind *out_kind,
                                      bool *out_has_private) {
  *out_key = NULL;
  *out_has_private = false;
  if (pem_n == 0 || pem_n > INT_MAX) return AGC_PKEY_PEM_BAD;
  if (!digest_ready()) return AGC_PKEY_PEM_FAILED;
  bool has_private = true;
  EVP_PKEY *pkey = key_from_pem(pem, pem_n, EVP_PKEY_KEYPAIR);
  if (!pkey) {
    has_private = false;
    pkey = key_from_pem(pem, pem_n, EVP_PKEY_PUBLIC_KEY);
  }
  if (!pkey) {
    ERR_clear_error();
    return AGC_PKEY_PEM_BAD;
  }
  if (!detect_pkey_kind(pkey, out_kind)) {
    EVP_PKEY_free(pkey);
    ERR_clear_error();
    return AGC_PKEY_PEM_UNSUPPORTED;
  }
  agc_pkey_pem_status status = AGC_PKEY_PEM_DONE;
  if (*out_kind == AGC_PKEY_EC)
    status = !is_p256(pkey)                 ? AGC_PKEY_PEM_UNSUPPORTED
             : !key_check(pkey, has_private) ? AGC_PKEY_PEM_BAD
                                            : AGC_PKEY_PEM_DONE;
  else if (*out_kind == AGC_PKEY_RSA)
    status = !rsa_size_ok(EVP_PKEY_get_bits(pkey))                 ? AGC_PKEY_PEM_RSA_SIZE
             : rsa_key_numbers(pkey) != AGC_RSA_DONE        ? AGC_PKEY_PEM_BAD
             : has_private && !rsa_private_consistent(pkey) ? AGC_PKEY_PEM_BAD
                                                            : AGC_PKEY_PEM_DONE;
  if (status != AGC_PKEY_PEM_DONE) {
    EVP_PKEY_free(pkey);
    ERR_clear_error();
    return status;
  }
  *out_key = pkey;
  *out_has_private = has_private;
  return AGC_PKEY_PEM_DONE;
}

void *agc_pkey_to_public(const void *key) {
  if (!key || !digest_ready()) return NULL;
  /* Round-trip through SubjectPublicKeyInfo DER so the returned handle holds no private key material. */
  OSSL_ENCODER_CTX *ectx =
    OSSL_ENCODER_CTX_new_for_pkey((const EVP_PKEY *)key, EVP_PKEY_PUBLIC_KEY, "DER", "SubjectPublicKeyInfo", NULL);
  unsigned char *der = NULL;
  size_t der_len = 0;
  bool encoded = ectx && OSSL_ENCODER_to_data(ectx, &der, &der_len) == 1 && der && der_len > 0;
  OSSL_ENCODER_CTX_free(ectx);
  if (!encoded) {
    OPENSSL_free(der);
    ERR_clear_error();
    return NULL;
  }
  EVP_PKEY *pub = NULL;
  OSSL_DECODER_CTX *dctx =
    OSSL_DECODER_CTX_new_for_pkey(&pub, "DER", "SubjectPublicKeyInfo", NULL, EVP_PKEY_PUBLIC_KEY, NULL, NULL);
  const unsigned char *at = der;
  size_t left = der_len;
  if (!dctx || OSSL_DECODER_from_data(dctx, &at, &left) != 1) {
    EVP_PKEY_free(pub);
    pub = NULL;
  }
  OSSL_DECODER_CTX_free(dctx);
  OPENSSL_free(der);
  if (!pub) ERR_clear_error();
  return pub;
}

bool agc_pkey_get_raw_private(const void *key, unsigned char *out, size_t *len) {
  if (!key || !digest_ready()) return false;
  if (EVP_PKEY_get_raw_private_key((const EVP_PKEY *)key, out, len) == 1) return true;
  ERR_clear_error();
  return false;
}

bool agc_pkey_get_raw_public(const void *key, unsigned char *out, size_t *len) {
  if (!key || !digest_ready()) return false;
  if (EVP_PKEY_get_raw_public_key((const EVP_PKEY *)key, out, len) == 1) return true;
  ERR_clear_error();
  return false;
}

bool agc_pkey_to_pem(const void *key, bool is_private, char **out, size_t *out_n) {
  *out = NULL;
  *out_n = 0;
  if (!key || !digest_ready()) return false;
  OSSL_ENCODER_CTX *ctx = OSSL_ENCODER_CTX_new_for_pkey(
    (const EVP_PKEY *)key, is_private ? EVP_PKEY_KEYPAIR : EVP_PKEY_PUBLIC_KEY, "PEM",
    is_private ? "PrivateKeyInfo" : "SubjectPublicKeyInfo", NULL);
  unsigned char *buf = NULL;
  size_t len = 0;
  bool done = ctx && OSSL_ENCODER_to_data(ctx, &buf, &len) == 1 && buf && len > 0;
  OSSL_ENCODER_CTX_free(ctx);
  if (!done) {
    if (buf) {
      if (is_private) OPENSSL_cleanse(buf, len);
      OPENSSL_free(buf);
    }
    ERR_clear_error();
    return false;
  }
  *out = (char *)buf;
  *out_n = len;
  return true;
}

void agc_pkey_pem_free(char *buf, size_t n, bool secret) {
  if (!buf) return;
  if (secret && n) OPENSSL_cleanse(buf, n);
  OPENSSL_free(buf);
}

static const char *sig_hash_name(agc_sig_hash hash) {
  switch (hash) {
    case AGC_SIG_SHA256: return "SHA256";
    case AGC_SIG_SHA384: return "SHA384";
    case AGC_SIG_SHA512: return "SHA512";
  }
  return NULL;
}

/* Starts ctx signing (or verifying) with key: Ed25519 with no digest (it hashes the data itself), ECDSA P-256 with
   SHA-256, or RSA with hash, in PKCS#1 v1.5 or in PSS with MGF1 on hash and a salt of the hash's length. */
static bool sig_init(EVP_MD_CTX *ctx, const void *key, agc_pkey_kind kind, agc_sig_hash hash, bool pss, bool sign) {
  if (kind != AGC_PKEY_ED25519 && kind != AGC_PKEY_EC && kind != AGC_PKEY_RSA) return false;
  const char *md = kind == AGC_PKEY_ED25519 ? NULL : kind == AGC_PKEY_EC ? "SHA256" : sig_hash_name(hash);
  if (kind == AGC_PKEY_RSA && !md) return false;
  EVP_PKEY_CTX *pctx = NULL;
  int started = sign ? EVP_DigestSignInit_ex(ctx, &pctx, md, NULL, NULL, (EVP_PKEY *)key, NULL)
                     : EVP_DigestVerifyInit_ex(ctx, &pctx, md, NULL, NULL, (EVP_PKEY *)key, NULL);
  if (started != 1) return false;
  if (kind != AGC_PKEY_RSA) return true;
  if (!pss) return EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PADDING) == 1;
  return EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PSS_PADDING) == 1 &&
         EVP_PKEY_CTX_set_rsa_mgf1_md_name(pctx, md, NULL) == 1 &&
         EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, RSA_PSS_SALTLEN_DIGEST) == 1;
}

bool agc_pkey_sign(const void *key, agc_pkey_kind kind, agc_sig_hash hash, bool pss, const unsigned char *data,
                   size_t data_n, unsigned char sig[AGC_PKEY_SIG_MAX_BYTES], size_t *sig_n) {
  static const unsigned char none = 0;
  *sig_n = 0;
  if (!key || !digest_ready()) return false;
  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  size_t len = AGC_PKEY_SIG_MAX_BYTES;
  /* The first EVP_DigestSign call, with no buffer, gives the signature's size, so OpenSSL never writes past sig. */
  bool done = ctx && sig_init(ctx, key, kind, hash, pss, true) && EVP_DigestSign(ctx, NULL, &len, NULL, 0) == 1 &&
              len > 0 && len <= AGC_PKEY_SIG_MAX_BYTES &&
              EVP_DigestSign(ctx, sig, &len, data_n ? data : &none, data_n) == 1 && len > 0 &&
              (kind != AGC_PKEY_ED25519 || len == AGC_ED25519_SIG_BYTES);
  EVP_MD_CTX_free(ctx);
  if (!done) {
    OPENSSL_cleanse(sig, AGC_PKEY_SIG_MAX_BYTES);
    ERR_clear_error();
    return false;
  }
  *sig_n = len;
  return true;
}

agc_sig_status agc_pkey_verify(const void *key, agc_pkey_kind kind, agc_sig_hash hash, bool pss,
                               const unsigned char *data, size_t data_n, const unsigned char *sig, size_t sig_n) {
  static const unsigned char none = 0;
  size_t most = kind == AGC_PKEY_EC ? AGC_ECDSA_P256_SIG_MAX_BYTES : AGC_PKEY_SIG_MAX_BYTES;
  if (kind == AGC_PKEY_ED25519 ? sig_n != AGC_ED25519_SIG_BYTES : sig_n == 0 || sig_n > most) return AGC_SIG_INVALID;
  if (!key || !digest_ready()) return AGC_SIG_FAILED;
  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  if (!ctx || !sig_init(ctx, key, kind, hash, pss, false)) {
    EVP_MD_CTX_free(ctx);
    ERR_clear_error();
    return AGC_SIG_FAILED;
  }
  int rc = EVP_DigestVerify(ctx, sig, sig_n, data_n ? data : &none, data_n);
  EVP_MD_CTX_free(ctx);
  if (rc == 1) return AGC_SIG_VALID;
  ERR_clear_error();
  return rc == 0 || rc == -1 ? AGC_SIG_INVALID : AGC_SIG_FAILED;
}

agc_derive_status agc_pkey_derive(const void *key, const void *peer, agc_pkey_kind kind,
                                  unsigned char secret[AGC_PKEY_SECRET_BYTES]) {
  static const unsigned char zeros[AGC_PKEY_SECRET_BYTES] = {0};
  if (!key || !peer || (kind != AGC_PKEY_X25519 && kind != AGC_PKEY_EC) || !digest_ready()) return AGC_DERIVE_FAILED;
  agc_derive_status status = AGC_DERIVE_FAILED;
  EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_from_pkey(NULL, (EVP_PKEY *)key, NULL);
  size_t len = AGC_PKEY_SECRET_BYTES;
  /* set_peer refuses a peer of another type or curve; validate = 1 adds EVP_PKEY_public_check (on the curve and in
     its group for EC, the length for X25519). After that, an X25519 derive fails only on the peer's point: OpenSSL
     refuses the all-zero secret of a low-order point (crypto/ec/ecx_key.c), and a build that does not is caught by the
     zero check. P-256 has cofactor 1, so a checked EC peer never gives zeros. */
  if (ctx && EVP_PKEY_derive_init(ctx) == 1 && EVP_PKEY_derive_set_peer_ex(ctx, (EVP_PKEY *)peer, 1) == 1) {
    bool derived = EVP_PKEY_derive(ctx, secret, &len) == 1 && len == AGC_PKEY_SECRET_BYTES;
    if (kind == AGC_PKEY_X25519)
      status = derived && CRYPTO_memcmp(secret, zeros, len) != 0 ? AGC_DERIVE_DONE : AGC_DERIVE_LOW_ORDER;
    else if (derived)
      status = AGC_DERIVE_DONE;
  }
  EVP_PKEY_CTX_free(ctx);
  ERR_clear_error();
  if (status != AGC_DERIVE_DONE) OPENSSL_cleanse(secret, AGC_PKEY_SECRET_BYTES);
  return status;
}

/* The OpenSSL parameter of JWK number m of an EC or RSA key, or NULL for one the key type does not have. */
static const char *jwk_param(agc_pkey_kind kind, agc_jwk_member m) {
  static const char *const ec[AGC_JWK_MEMBERS] = {
    [AGC_JWK_X] = OSSL_PKEY_PARAM_EC_PUB_X, [AGC_JWK_Y] = OSSL_PKEY_PARAM_EC_PUB_Y, [AGC_JWK_D] = OSSL_PKEY_PARAM_PRIV_KEY};
  static const char *const rsa[AGC_JWK_MEMBERS] = {
    [AGC_JWK_N] = OSSL_PKEY_PARAM_RSA_N,         [AGC_JWK_E] = OSSL_PKEY_PARAM_RSA_E,
    [AGC_JWK_D] = OSSL_PKEY_PARAM_RSA_D,         [AGC_JWK_P] = OSSL_PKEY_PARAM_RSA_FACTOR1,
    [AGC_JWK_Q] = OSSL_PKEY_PARAM_RSA_FACTOR2,   [AGC_JWK_DP] = OSSL_PKEY_PARAM_RSA_EXPONENT1,
    [AGC_JWK_DQ] = OSSL_PKEY_PARAM_RSA_EXPONENT2, [AGC_JWK_QI] = OSSL_PKEY_PARAM_RSA_COEFFICIENT1};
  if (m >= AGC_JWK_MEMBERS) return NULL;
  return kind == AGC_PKEY_EC ? ec[m] : kind == AGC_PKEY_RSA ? rsa[m] : NULL;
}

/* An OKP key from x, and d when is_private: the public key OpenSSL derives from d must be x. */
static EVP_PKEY *okp_from_jwk(agc_pkey_kind kind, bool is_private, const agc_jwk_numbers *num) {
  const unsigned char *x = num->data[AGC_JWK_X], *d = num->data[AGC_JWK_D];
  if (!x || num->n[AGC_JWK_X] != AGC_ED25519_KEY_BYTES) return NULL;
  if (!is_private) return agc_pkey_from_raw(kind, false, x, num->n[AGC_JWK_X]);
  if (!d || num->n[AGC_JWK_D] != AGC_ED25519_KEY_BYTES) return NULL;
  EVP_PKEY *pkey = agc_pkey_from_raw(kind, true, d, num->n[AGC_JWK_D]);
  unsigned char pub[AGC_ED25519_KEY_BYTES];
  size_t len = sizeof pub;
  if (pkey && (!agc_pkey_get_raw_public(pkey, pub, &len) || len != sizeof pub || CRYPTO_memcmp(pub, x, len) != 0)) {
    EVP_PKEY_free(pkey);
    pkey = NULL;
  }
  return pkey;
}

/* Pushes number m as the BIGNUM parameter of kind; true when the number is there and pushed. */
static bool push_number(OSSL_PARAM_BLD *bld, BIGNUM **bn, agc_pkey_kind kind, agc_jwk_member m,
                        const agc_jwk_numbers *num) {
  if (!num->data[m] || num->n[m] == 0 || num->n[m] > AGC_JWK_NUMBER_MAX_BYTES) return false;
  /* A secure BIGNUM puts its number in the secure block of the parameters, which OSSL_PARAM_free cleanses. */
  *bn = BN_secure_new();
  return *bn && BN_bin2bn(num->data[m], (int)num->n[m], *bn) && OSSL_PARAM_BLD_push_BN(bld, jwk_param(kind, m), *bn) == 1;
}

/* An EC P-256 or RSA key from its numbers, through OpenSSL's parameter builder. */
static EVP_PKEY *params_from_jwk(agc_pkey_kind kind, bool is_private, const agc_jwk_numbers *num) {
  static const agc_jwk_member rsa[] = {AGC_JWK_N, AGC_JWK_E, AGC_JWK_D, AGC_JWK_P,
                                       AGC_JWK_Q, AGC_JWK_DP, AGC_JWK_DQ, AGC_JWK_QI};
  BIGNUM *bn[8] = {NULL};
  OSSL_PARAM_BLD *bld = OSSL_PARAM_BLD_new();
  bool built = bld != NULL;
  unsigned char point[AGC_EC_P256_POINT_BYTES];
  if (built && kind == AGC_PKEY_EC) {
    const size_t half = (AGC_EC_P256_POINT_BYTES - 1) / 2;
    built = num->data[AGC_JWK_X] && num->n[AGC_JWK_X] == half && num->data[AGC_JWK_Y] && num->n[AGC_JWK_Y] == half &&
            (!is_private || num->n[AGC_JWK_D] == half);
    if (built) {
      point[0] = 0x04;
      memcpy(point + 1, num->data[AGC_JWK_X], half);
      memcpy(point + 1 + half, num->data[AGC_JWK_Y], half);
      built = OSSL_PARAM_BLD_push_utf8_string(bld, OSSL_PKEY_PARAM_GROUP_NAME, "prime256v1", 0) == 1 &&
              OSSL_PARAM_BLD_push_octet_string(bld, OSSL_PKEY_PARAM_PUB_KEY, point, sizeof point) == 1 &&
              (!is_private || push_number(bld, &bn[0], kind, AGC_JWK_D, num));
    }
  } else if (built) {
    for (size_t k = 0; built && k < (is_private ? 8 : 2); k++) built = push_number(bld, &bn[k], kind, rsa[k], num);
  }
  OSSL_PARAM *params = built ? OSSL_PARAM_BLD_to_param(bld) : NULL;
  EVP_PKEY_CTX *ctx = params ? EVP_PKEY_CTX_new_from_name(NULL, kind == AGC_PKEY_EC ? "EC" : "RSA", NULL) : NULL;
  EVP_PKEY *pkey = NULL;
  if (ctx && EVP_PKEY_fromdata_init(ctx) == 1)
    (void)EVP_PKEY_fromdata(ctx, &pkey, is_private ? EVP_PKEY_KEYPAIR : EVP_PKEY_PUBLIC_KEY, params);
  EVP_PKEY_CTX_free(ctx);
  OSSL_PARAM_free(params);
  OSSL_PARAM_BLD_free(bld);
  for (size_t k = 0; k < 8; k++) BN_clear_free(bn[k]);
  return pkey;
}

agc_pkey_pem_status agc_pkey_from_jwk(agc_pkey_kind kind, bool is_private, const agc_jwk_numbers *numbers,
                                      void **out_key, size_t *out_size) {
  *out_key = NULL;
  *out_size = 0;
  if (!digest_ready()) return AGC_PKEY_PEM_FAILED;
  bool okp = kind == AGC_PKEY_ED25519 || kind == AGC_PKEY_X25519;
  if (!okp && kind != AGC_PKEY_EC && kind != AGC_PKEY_RSA) return AGC_PKEY_PEM_UNSUPPORTED;
  EVP_PKEY *pkey = okp ? okp_from_jwk(kind, is_private, numbers) : params_from_jwk(kind, is_private, numbers);
  agc_pkey_pem_status status = pkey ? AGC_PKEY_PEM_DONE : AGC_PKEY_PEM_BAD;
  if (pkey && kind == AGC_PKEY_EC && !key_check(pkey, is_private)) status = AGC_PKEY_PEM_BAD;
  if (pkey && kind == AGC_PKEY_RSA)
    status = !rsa_size_ok(EVP_PKEY_get_bits(pkey))                ? AGC_PKEY_PEM_RSA_SIZE
             : rsa_key_numbers(pkey) != AGC_RSA_DONE               ? AGC_PKEY_PEM_BAD
             : is_private && !rsa_private_consistent(pkey) ? AGC_PKEY_PEM_BAD
                                                           : AGC_PKEY_PEM_DONE;
  ERR_clear_error();
  if (status != AGC_PKEY_PEM_DONE) {
    EVP_PKEY_free(pkey);
    return status;
  }
  *out_key = pkey;
  *out_size = (size_t)EVP_PKEY_get_size(pkey);
  return AGC_PKEY_PEM_DONE;
}

bool agc_pkey_jwk_number(const void *key, agc_pkey_kind kind, agc_jwk_member m,
                         unsigned char out[AGC_JWK_NUMBER_MAX_BYTES], size_t *len) {
  *len = 0;
  if (!key || !digest_ready()) return false;
  if (kind == AGC_PKEY_ED25519 || kind == AGC_PKEY_X25519) {
    if (m != AGC_JWK_X && m != AGC_JWK_D) return false;
    *len = AGC_JWK_NUMBER_MAX_BYTES;
    return m == AGC_JWK_D ? agc_pkey_get_raw_private(key, out, len) : agc_pkey_get_raw_public(key, out, len);
  }
  const char *param = jwk_param(kind, m);
  BIGNUM *bn = NULL;
  bool done = param && EVP_PKEY_get_bn_param((const EVP_PKEY *)key, param, &bn) == 1;
  int size = !done ? -1 : kind == AGC_PKEY_EC ? (AGC_EC_P256_POINT_BYTES - 1) / 2 : BN_num_bytes(bn);
  done = done && size > 0 && size <= AGC_JWK_NUMBER_MAX_BYTES && BN_bn2binpad(bn, out, size) == size;
  BN_clear_free(bn);
  ERR_clear_error();
  if (done) *len = (size_t)size;
  return done;
}

bool agc_ecdsa_der_to_raw(const unsigned char *der, size_t der_n, unsigned char raw[AGC_ECDSA_P256_RAW_BYTES]) {
  const int half = AGC_ECDSA_P256_RAW_BYTES / 2;
  const unsigned char *at = der;
  ECDSA_SIG *sig = der_n <= AGC_ECDSA_P256_SIG_MAX_BYTES ? d2i_ECDSA_SIG(NULL, &at, (long)der_n) : NULL;
  const BIGNUM *r = NULL, *s = NULL;
  if (sig) ECDSA_SIG_get0(sig, &r, &s);
  bool done = sig && BN_bn2binpad(r, raw, half) == half && BN_bn2binpad(s, raw + half, half) == half;
  ECDSA_SIG_free(sig);
  ERR_clear_error();
  return done;
}

bool agc_ecdsa_raw_to_der(const unsigned char raw[AGC_ECDSA_P256_RAW_BYTES],
                          unsigned char der[AGC_ECDSA_P256_SIG_MAX_BYTES], size_t *der_n) {
  const int half = AGC_ECDSA_P256_RAW_BYTES / 2;
  *der_n = 0;
  ECDSA_SIG *sig = ECDSA_SIG_new();
  BIGNUM *r = BN_bin2bn(raw, half, NULL), *s = BN_bin2bn(raw + half, half, NULL);
  bool done = sig && r && s && ECDSA_SIG_set0(sig, r, s) == 1;
  if (!done) {
    BN_free(r);
    BN_free(s);
  }
  /* i2d with a NULL buffer gives the size first, so OpenSSL never writes past der. */
  int size = done ? i2d_ECDSA_SIG(sig, NULL) : 0;
  unsigned char *at = der;
  done = done && size > 0 && size <= AGC_ECDSA_P256_SIG_MAX_BYTES && i2d_ECDSA_SIG(sig, &at) == size;
  ECDSA_SIG_free(sig);
  ERR_clear_error();
  if (done) *der_n = (size_t)size;
  return done;
}
