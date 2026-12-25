/*
 * The crypto builtins (agc_crypto_builtins), the OpenSSL family: Digest hashes,
 * HMACs (RFC 2104), HMAC.secure_compare, OpenSSL.Random, Triple DES CBC and
 * AES-256-GCM (Cipher), CMAC, PBKDF2 and scrypt (KDF, compute jobs), RSA-OAEP
 * (RSA), OpenSSL.PKey (key handles, Ed25519, ECDSA P-256, RSA signatures, RSA
 * key generation as a compute job, X25519 and ECDH key agreement, JWK import and export, ECDSA in the raw r||s form
 * of JWS) from digest.h, Base64 and hex in plain C.
 * Service layer. Design: docs/vm/02-reference-behavior.md §2.3;
 * Base64/hex follow RFC 4648 and Ruby, OpenSSL.Random.uuid RFC 9562.
 */
#include "services.h"
#include "digest.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Ruby's encode64 (pack "m") writes 45 bytes, 60 characters, per line, each line ending in a newline. */
#define B64_LINE 60

/* The alphabets of RFC 4648: §4 (base64) and §5 (base64url). */
static const char b64_standard[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const char b64_urlsafe[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
static const char hex_digits[] = "0123456789abcdef";

/* The algorithm of a key derivation, for kdf_compute. */
typedef struct {
  bool scrypt;
  uint64_t iterations; /* PBKDF2 */
  uint64_t n, r, p;    /* scrypt */
  size_t memory;       /* what scrypt takes while it runs; 0 for PBKDF2 */
} kdf_params;

/* One key derivation on the compute pool. The password, the salt and the key are malloc'd, so the pool thread touches
   no GC memory; the done half copies the key into a Bytes. Only the pool work writes `key` and `derived`; the done
   half (or `drop`, for a job dropped unfinished) owns the rest and wipes the password and the key before it frees
   them. `held` is what the job counts against --max-heap (agc_heap_try) from the call until kdf_free: the memory of
   the derivation, the copies and the key. */
typedef struct {
  kdf_params kdf;
  CC_OWNS uint8_t *password, *salt, *key;
  size_t password_n, salt_n, key_n, held;
  uint32_t span;
  bool ran, derived;
} kdf_job;

/* An RSA key generation on the compute pool: a 16384-bit key takes OpenSSL a minute or more, so it never runs on a
   scheduler. Like a KDF job, it runs to its end once started; a cancel drops the key. Only the pool work writes `key`
   and `ran`; the done half or `drop` frees the key it does not hand on. */
typedef struct {
  int bits;
  uint32_t span;
  void *key;
  bool ran;
} rsa_keygen_job;

/* The JWK of a key kind: its kty and crv (RFC 7518 §6.1, RFC 8037 §2), the alg values a handle of the kind can do
   (RFC 7518 §3.1 and §4.1, RFC 8037 §3.1, RFC 9864 for "Ed25519"), and the numbers of its public and private forms. An
   RSA key takes RSA-OAEP and RSA-OAEP-256, for its public PEM to reach OpenSSL.RSA.public_encrypt_oaep, and not the
   deprecated RSA1_5. The alg gates the import only: the handle keeps no alg, use or key_ops. */
typedef struct {
  agc_pkey_kind kind;
  const char *kty, *crv;
  const char *algs[9];
  uint32_t public_numbers, private_numbers;
} jwk_form;

/* The message of a failed hash, by agc_digest_kind. */
static const char *const digest_missing[] = {
  [AGC_DIGEST_MD5] = "MD5 is not available",
  [AGC_DIGEST_SHA1] = "SHA-1 is not available",
  [AGC_DIGEST_SHA256] = "SHA-256 is not available",
  [AGC_DIGEST_SHA512] = "SHA-512 is not available",
};

/* The message of a failed HMAC, by agc_digest_kind. Only the kinds with an HMAC builtin have an entry. */
static const char *const hmac_missing[] = {
  [AGC_DIGEST_SHA256] = "HMAC-SHA256 is not available",
  [AGC_DIGEST_SHA512] = "HMAC-SHA512 is not available",
};

/* A String of len ASCII bytes for the caller to fill before it stores it anywhere, or the run's shared empty String. */
static agc_string *ascii_string(agc_vm *vm, size_t len) {
  return len ? agc_new_string(len, len) : vm->rt->empty_string;
}

/* Base64 of n bytes in the given alphabet. pad writes the '=' of a short last group (RFC 4648 §3.2); lines puts a
   newline after every B64_LINE characters and after the last one, as Ruby's encode64 does (nothing for no bytes). */
static agc_value b64_encode(agc_vm *vm, const uint8_t *in, size_t n, const char *alphabet, bool pad, bool lines) {
  size_t rest = n % 3;
  size_t len = agc_size_add(agc_size_mul(n / 3, 4), rest == 0 ? 0 : pad ? 4 : rest + 1);
  if (lines) len = agc_size_add(len, len / B64_LINE + (len % B64_LINE != 0));
  agc_string *text = ascii_string(vm, len);
  char *out = text->data;
  size_t o = 0, column = 0;
  for (size_t i = 0; i < n; i += 3) {
    uint32_t group = (uint32_t)in[i] << 16;
    if (i + 1 < n) group |= (uint32_t)in[i + 1] << 8;
    if (i + 2 < n) group |= in[i + 2];
    size_t chars = n - i >= 3 ? 4 : n - i + 1;
    for (size_t k = 0; k < 4; k++) {
      if (k < chars) out[o++] = alphabet[(group >> (18 - 6 * k)) & 63];
      else if (pad) out[o++] = '=';
    }
    /* 60 is a multiple of 4, so a line ends only between groups. */
    column += 4;
    if (lines && (column == B64_LINE || n - i <= 3)) {
      out[o++] = '\n';
      column = 0;
    }
  }
  return agc_string_value(text);
}

/* The value of a base64 character, or -1. url also takes the base64url '-' and '_', as Ruby's urlsafe_decode64 does
   (it maps them to '+' and '/', which stay valid too). */
static int b64_digit(uint8_t c, bool url) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+' || (url && c == '-')) return 62;
  if (c == '/' || (url && c == '_')) return 63;
  return -1;
}

/* Ruby's strict_decode64 (unpack "m0" in pack.c): whole groups of four, '=' only as the last one or two characters
   of the text, nothing outside the alphabet, and zero bits after the last byte. out has room for n bytes. Returns
   the number of bytes, or SIZE_MAX for invalid text. */
static size_t b64_strict(const uint8_t *s, size_t n, bool url, uint8_t *out) {
  size_t i = 0, o = 0;
  int a = -1, b = -1, c = 0, d = 0;
  while (i < n) {
    a = b64_digit(s[i++], url);
    if (i >= n || a < 0) return SIZE_MAX;
    b = b64_digit(s[i++], url);
    if (i >= n || b < 0) return SIZE_MAX;
    c = d = -1;
    if (s[i] == '=') {
      if (i + 2 == n && s[i + 1] == '=') break;
      return SIZE_MAX;
    }
    c = b64_digit(s[i++], url);
    if (i >= n || c < 0) return SIZE_MAX;
    if (i + 1 == n && s[i] == '=') break;
    d = b64_digit(s[i++], url);
    if (d < 0) return SIZE_MAX;
    out[o++] = (uint8_t)(a << 2 | b >> 4);
    out[o++] = (uint8_t)(b << 4 | c >> 2);
    out[o++] = (uint8_t)(c << 6 | d);
  }
  if (c < 0) {
    if (b & 0xf) return SIZE_MAX;
    out[o++] = (uint8_t)(a << 2 | b >> 4);
  } else if (d < 0) {
    if (c & 0x3) return SIZE_MAX;
    out[o++] = (uint8_t)(a << 2 | b >> 4);
    out[o++] = (uint8_t)(b << 4 | c >> 2);
  }
  return o;
}

/* Ruby's decode64 (unpack "m" in pack.c), which never fails: a character outside the alphabet is skipped, a '=' in
   the first two places of a group is skipped and one in the last two places ends the text, a last group of two or
   three characters gives one or two bytes (its spare bits are dropped) and a lone last character gives nothing.
   out has room for n bytes. Returns the number of bytes. */
static size_t b64_lenient(const uint8_t *s, size_t n, uint8_t *out) {
  size_t i = 0, o = 0;
  int a = -1, b = -1, c = -1, d = -1;
  while (i < n) {
    a = b = c = d = -1;
    while (i < n && (a = b64_digit(s[i], false)) < 0) i++;
    if (i >= n) break;
    i++;
    while (i < n && (b = b64_digit(s[i], false)) < 0) i++;
    if (i >= n) break;
    i++;
    while (i < n && s[i] != '=' && (c = b64_digit(s[i], false)) < 0) i++;
    if (i >= n || s[i] == '=') break;
    i++;
    while (i < n && s[i] != '=' && (d = b64_digit(s[i], false)) < 0) i++;
    if (i >= n || s[i] == '=') break;
    i++;
    out[o++] = (uint8_t)(a << 2 | b >> 4);
    out[o++] = (uint8_t)(b << 4 | c >> 2);
    out[o++] = (uint8_t)(c << 6 | d);
    a = -1;
  }
  if (a >= 0 && b >= 0) {
    out[o++] = (uint8_t)(a << 2 | b >> 4);
    if (c >= 0) out[o++] = (uint8_t)(b << 4 | c >> 2);
  }
  return o;
}

/* The n bytes at data as a new Bytes, or the empty one. */
static agc_value byte_value(const uint8_t *data, size_t n) { return agc_bytes_value(agc_make_bytes(data, n)); }

/* Base64.encode64(data): RFC 4648 base64 with padding, in lines of 60 characters that each end in a newline. Every
   text-form row charges AGC_COST_SIZE, since the work grows with the argument, and runs without the shared lock, since
   it reads only its argument. */
static agc_value builtin_encode64(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  size_t n;
  const uint8_t *bytes = agc_bytes_data(vm, args[0], &n);
  return b64_encode(vm, bytes, n, b64_standard, true, true);
}

/* Base64.strict_encode64(data): RFC 4648 base64 with padding, on one line with no newline. */
static agc_value builtin_strict_encode64(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  size_t n;
  const uint8_t *bytes = agc_bytes_data(vm, args[0], &n);
  return b64_encode(vm, bytes, n, b64_standard, true, false);
}

/* Base64.urlsafe_encode64(data, padding): the base64url alphabet of RFC 4648 §5, with or without the '=' padding. */
static agc_value builtin_urlsafe_encode64(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  size_t n;
  const uint8_t *bytes = agc_bytes_data(vm, args[0], &n);
  return b64_encode(vm, bytes, n, b64_urlsafe, agc_as_bool(vm, args[1]), false);
}

/* Base64.decode64(text): the bytes of base64 text, read as Ruby's decode64 reads it (b64_lenient); never an error. */
static agc_value builtin_decode64(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  const agc_string *s = agc_as_string(vm, args[0]);
  uint8_t *out = agc_alloc_atomic(s->bytes ? s->bytes : 1);
  return byte_value(out, b64_lenient((const uint8_t *)s->data, s->bytes, out));
}

/* Base64.strict_decode64(text): ok(bytes) of padded base64, or error("invalid base64") (b64_strict). */
static agc_value builtin_strict_decode64(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  const agc_string *s = agc_as_string(vm, args[0]);
  uint8_t *out = agc_alloc_atomic(s->bytes ? s->bytes : 1);
  size_t n = b64_strict((const uint8_t *)s->data, s->bytes, false, out);
  if (n == SIZE_MAX) return agc_error(vm, AGC_KIND_ARGUMENT, "invalid base64");
  return agc_result_value(true, byte_value(out, n));
}

/* Base64.urlsafe_decode64(text): as in Ruby, text that does not end in '=' and whose length is not a multiple of
   four gets the missing '=' first; then it decodes strictly, in either alphabet. The padded last group is decoded
   from a local copy: strict text has no '=' before its last group, so the whole groups before it decode alone. */
static agc_value builtin_urlsafe_decode64(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  const agc_string *s = agc_as_string(vm, args[0]);
  const uint8_t *text = (const uint8_t *)s->data;
  size_t n = s->bytes, rest = n % 4, got;
  uint8_t *out = agc_alloc_atomic(agc_size_add(n, 3));
  /* Ruby counts characters, not bytes; they differ only for text with a non-ASCII byte, which fails either way. */
  if (rest != 0 && text[n - 1] != '=') {
    size_t whole = n - rest;
    uint8_t last[4] = {'=', '=', '=', '='};
    memcpy(last, text + whole, rest);
    got = memchr(text, '=', whole) ? SIZE_MAX : b64_strict(text, whole, true, out);
    size_t tail = got == SIZE_MAX ? SIZE_MAX : b64_strict(last, 4, true, out + got);
    got = tail == SIZE_MAX ? SIZE_MAX : got + tail;
  } else {
    got = b64_strict(text, n, true, out);
  }
  if (got == SIZE_MAX) return agc_error(vm, AGC_KIND_ARGUMENT, "invalid base64");
  return agc_result_value(true, byte_value(out, got));
}

/* OpenSSL.Digest.hexencode(data): two lowercase hex digits per byte, as Ruby's Digest.hexencode writes them.
   OpenSSL.Digest.hexdecode is Agentica's own inverse: Ruby has no named hex decoder. */
static agc_value hex_text(agc_vm *vm, const uint8_t *bytes, size_t n) {
  agc_string *text = ascii_string(vm, agc_size_mul(n, 2));
  for (size_t k = 0; k < n; k++) {
    text->data[2 * k] = hex_digits[bytes[k] >> 4];
    text->data[2 * k + 1] = hex_digits[bytes[k] & 15];
  }
  return agc_string_value(text);
}

static agc_value builtin_hexencode(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  size_t n;
  const uint8_t *bytes = agc_bytes_data(vm, args[0], &n);
  return hex_text(vm, bytes, n);
}

static int hex_value(uint8_t c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

/* OpenSSL.Digest.hexdecode(text): ok(bytes) of an even number of hex digits in either case, or error("invalid hex") for
   an odd length or any other character (no spaces, no "0x"). */
static agc_value builtin_hexdecode(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  const agc_string *s = agc_as_string(vm, args[0]);
  const uint8_t *text = (const uint8_t *)s->data;
  if (s->bytes % 2) return agc_error(vm, AGC_KIND_ARGUMENT, "invalid hex");
  size_t n = s->bytes / 2;
  uint8_t *out = agc_alloc_atomic(n ? n : 1);
  for (size_t k = 0; k < n; k++) {
    int high = hex_value(text[2 * k]), low = hex_value(text[2 * k + 1]);
    if (high < 0 || low < 0) return agc_error(vm, AGC_KIND_ARGUMENT, "invalid hex");
    out[k] = (uint8_t)(high << 4 | low);
  }
  return agc_result_value(true, byte_value(out, n));
}

/* The calls into libcrypto (digest_compute, hmac_compute, secure_draw, cipher_compute, cmac_compute, gcm_compute,
   kdf_compute and rsa_compute below) each have their own out-of-line function whose only callees are the adapter,
   memset and agc_fail. vm/tools/tsan.supp names these eight and nothing else, so a TSan report about OpenSSL's fetch
   caches is suppressed while a race in the VM code around them (such as reading a list another task holds) is still
   reported. TSan unwinds by frame pointers, which libcrypto does not keep, so a report skips the adapter function and
   shows its caller first: these must stay real frames (noinline, and not a tail call). */
static __attribute__((noinline)) size_t digest_compute(agc_vm *vm, agc_digest_kind kind, const uint8_t *bytes, size_t n,
                                                       unsigned char out[AGC_DIGEST_MAX_BYTES], uint32_t span) {
  size_t len = agc_digest(kind, bytes, n, out);
  if (!len) agc_fail(vm, "RUNTIME-INTERNAL", digest_missing[kind], span);
  return len;
}

static __attribute__((noinline)) size_t hmac_compute(agc_vm *vm, agc_digest_kind kind, const uint8_t *key,
                                                     size_t key_n, const uint8_t *data, size_t n,
                                                     unsigned char out[AGC_DIGEST_MAX_BYTES], uint32_t span) {
  size_t len = agc_hmac(kind, key, key_n, data, n, out);
  if (!len) agc_fail(vm, "RUNTIME-INTERNAL", hmac_missing[kind], span);
  return len;
}

/* Digest.<kind>(data) and its _hexdigest form: the digest of the bytes, as bytes (Ruby's Digest::SHA256.digest) or
   as lowercase hex (hexdigest). The work grows with the data, so the rows charge AGC_COST_SIZE
   (docs/vm/10-io-scheduler.md §10.2.1). Like List.sort or String.from_bytes the call is not split: the task yields
   after it once the cost spends its turn. It runs without the shared lock, since it reads only its argument. */
static agc_value digest_value(agc_vm *vm, agc_value *args, uint32_t span, agc_digest_kind kind, bool hex) {
  size_t n;
  const uint8_t *bytes = agc_bytes_data(vm, args[0], &n);
  unsigned char digest[AGC_DIGEST_MAX_BYTES];
  size_t len = digest_compute(vm, kind, bytes, n, digest, span);
  return hex ? hex_text(vm, digest, len) : byte_value(digest, len);
}

/* OpenSSL.HMAC.<kind>(key, data) and its _hexdigest form: the HMAC of the data under the key, as bytes (Ruby's
   OpenSSL::HMAC.digest) or as lowercase hex (hexdigest). Cost and lock as digest_value. */
static agc_value hmac_value(agc_vm *vm, agc_value *args, uint32_t span, agc_digest_kind kind, bool hex) {
  size_t key_n, n;
  const uint8_t *key = agc_bytes_data(vm, args[0], &key_n);
  const uint8_t *data = agc_bytes_data(vm, args[1], &n);
  unsigned char mac[AGC_DIGEST_MAX_BYTES];
  size_t len = hmac_compute(vm, kind, key, key_n, data, n, mac, span);
  return hex ? hex_text(vm, mac, len) : byte_value(mac, len);
}

/* Fills the n bytes at out from the secure random source. A failed draw stops the run: it never gives weak, partial
   or zero bytes in place of random ones. One of the libcrypto wrappers that vm/tools/tsan.supp names (see
   digest_compute). */
static __attribute__((noinline)) void secure_draw(agc_vm *vm, uint8_t *out, size_t n, uint32_t span) {
  if (!agc_secure_random(out, n)) agc_fail(vm, "RUNTIME-INTERNAL", "the secure random source failed", span);
}

/* OpenSSL.Random.random_bytes(n) and hex(n) draw at most AGC_MAX_LIST_COUNT bytes (1 MiB), the bound of the other
   builtins that make a list from a count (List#*, Range#to_a, IO.read_bytes). Keys, salts and tokens are 16 to 64
   bytes; the bound makes a wrong count such as 10 ** 12 fail at the argument instead of asking for terabytes of
   memory. Ruby has no bound. */
static size_t secure_count(agc_vm *vm, agc_value arg, const char *bad_count, uint32_t span) {
  int64_t count = agc_as_int(vm, arg);
  if (count < 0 || count > AGC_MAX_LIST_COUNT) agc_fail(vm, "RUNTIME-INVALID-COUNT", bad_count, span + 1);
  return (size_t)count;
}

/* n bytes drawn into a GC-atomic scratch block, for OpenSSL.Random.hex, which copies them into its text. */
static const uint8_t *secure_scratch(agc_vm *vm, size_t n, uint32_t span) {
  uint8_t *out = agc_alloc_atomic(n ? n : 1);
  secure_draw(vm, out, n, span);
  return out;
}

/* OpenSSL.Random.random_bytes(n): n bytes from OpenSSL's CSPRNG (RAND_bytes), unlike the seeded Random. The rows charge
   AGC_COST_SIZE, since the work grows with n (the result's items), and run without the shared lock: OpenSSL 3 keeps
   one generator per thread. */
static agc_value builtin_random_bytes(agc_vm *vm, agc_value *args, uint32_t span) {
  size_t n = secure_count(vm, args[0], "OpenSSL.Random.random_bytes needs n between 0 and 1048576", span);
  if (n == 0) return agc_bytes_value(agc_empty_bytes());
  /* Drawn straight into the result, so no second copy of the secret stays behind in a dead block. */
  agc_bytes *b = agc_new_bytes(n);
  secure_draw(vm, b->data, n, span);
  return agc_bytes_value(b);
}

/* OpenSSL.Random.hex(n): n random bytes as 2n lowercase hex digits, as Ruby's. */
static agc_value builtin_random_hex(agc_vm *vm, agc_value *args, uint32_t span) {
  size_t n = secure_count(vm, args[0], "OpenSSL.Random.hex needs n between 0 and 1048576", span);
  return hex_text(vm, secure_scratch(vm, n, span), n);
}

/* OpenSSL.Random.uuid: a version 4 UUID (RFC 9562 §5.4), 122 random bits in the lowercase 8-4-4-4-12 form. */
static agc_value builtin_random_uuid(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  uint8_t b[16];
  secure_draw(vm, b, sizeof b, span);
  b[6] = (uint8_t)((b[6] & 0x0f) | 0x40); /* version 4 in the high nibble of byte 6 */
  b[8] = (uint8_t)((b[8] & 0x3f) | 0x80); /* variant 10xx in the high bits of byte 8 */
  agc_string *text = ascii_string(vm, 36);
  size_t o = 0;
  for (size_t k = 0; k < sizeof b; k++) {
    if (k == 4 || k == 6 || k == 8 || k == 10) text->data[o++] = '-';
    text->data[o++] = hex_digits[b[k] >> 4];
    text->data[o++] = hex_digits[b[k] & 15];
  }
  return agc_string_value(text);
}

/* OpenSSL.HMAC.secure_compare(a, b): Ruby's OpenSSL.secure_compare, for checking a received MAC or token against the
   expected one. Like Ruby it compares the SHA-256 digests of the two values in constant time (CRYPTO_memcmp), so values
   of other lengths give false in a time that depends on the lengths only, never on the bytes or on where they differ.
   Equal digests then also need equal bytes, as Ruby's `&& a == b` does, so a SHA-256 collision cannot pass; that second
   compare runs only when the digests match, so its branch tells nothing the answer does not. The time grows with the
   lengths, which the row charges (AGC_COST_SIZE), and the call runs without the shared lock, as HMAC does. */
static agc_value builtin_secure_compare(agc_vm *vm, agc_value *args, uint32_t span) {
  size_t a_n, b_n;
  const uint8_t *a = agc_bytes_data(vm, args[0], &a_n);
  const uint8_t *b = agc_bytes_data(vm, args[1], &b_n);
  unsigned char a_digest[AGC_DIGEST_MAX_BYTES], b_digest[AGC_DIGEST_MAX_BYTES];
  size_t len = digest_compute(vm, AGC_DIGEST_SHA256, a, a_n, a_digest, span);
  digest_compute(vm, AGC_DIGEST_SHA256, b, b_n, b_digest, span);
  bool same = agc_secure_equal(a_digest, b_digest, len);
  return agc_bool(same && a_n == b_n && agc_secure_equal(a, b, a_n));
}

/* Runs Triple DES CBC over the n bytes at data into out, whose bytes the caller checked (agc_des_ede3_cbc). A library
   failure stops the run and leaves no partial output: out is cleared first. One of the libcrypto wrappers that
   vm/tools/tsan.supp names (see digest_compute). */
static __attribute__((noinline)) void cipher_compute(agc_vm *vm, bool encrypt, const uint8_t *key, size_t key_n,
                                                     const uint8_t *iv, const uint8_t *data, size_t n, uint8_t *out,
                                                     uint32_t span) {
  if (!agc_des_ede3_cbc(encrypt, key, key_n, iv, data, n, out)) {
    memset(out, 0, n);
    agc_fail(vm, "RUNTIME-INTERNAL", "Triple DES is not available", span);
  }
}

/* Writes the CMAC tag of the n bytes at data into out and returns its length (agc_cmac); the caller checked the key
   size. A library failure stops the run. One of the libcrypto wrappers that vm/tools/tsan.supp names (see
   digest_compute). */
static __attribute__((noinline)) size_t cmac_compute(agc_vm *vm, agc_cmac_cipher cipher, const uint8_t *key,
                                                     size_t key_n, const uint8_t *data, size_t n,
                                                     unsigned char out[AGC_CMAC_MAX_BYTES], uint32_t span) {
  size_t len = agc_cmac(cipher, key, key_n, data, n, out);
  if (!len) agc_fail(vm, "RUNTIME-INTERNAL", "CMAC is not available", span);
  return len;
}

/* OpenSSL.Cipher.des_ede3_cbc_encrypt(key, iv, data) and _decrypt: Triple DES (OpenSSL's des-ede3-cbc) with no padding,
   for payment formats that need it, never for new designs. A key that is not 16 (two-key) or 24 bytes, an IV that is
   not 8 bytes or data that is not whole 8-byte blocks is an error Result, checked before any work, so there is never
   partial output; a caller pads the data as its scheme says. Cost and lock as digest_value. */
static agc_value des_ede3_cbc_value(agc_vm *vm, agc_value *args, uint32_t span, bool encrypt) {
  size_t key_n, iv_n, n;
  const uint8_t *key = agc_bytes_data(vm, args[0], &key_n);
  const uint8_t *iv = agc_bytes_data(vm, args[1], &iv_n);
  const uint8_t *data = agc_bytes_data(vm, args[2], &n);
  if (key_n != 16 && key_n != 24) return agc_error(vm, AGC_KIND_CRYPTO_KEY, "Triple DES needs a key of 16 or 24 bytes");
  if (iv_n != AGC_DES_BLOCK_BYTES) return agc_error(vm, AGC_KIND_ARGUMENT, "Triple DES CBC needs an iv of 8 bytes");
  if (n % AGC_DES_BLOCK_BYTES != 0)
    return agc_error(vm, AGC_KIND_ARGUMENT, "Triple DES CBC needs data in whole blocks of 8 bytes");
  if (n == 0) return agc_result_value(true, agc_bytes_value(agc_empty_bytes()));
  agc_bytes *out = agc_new_bytes(n);
  cipher_compute(vm, encrypt, key, key_n, iv, data, n, out->data, span);
  return agc_result_value(true, agc_bytes_value(out));
}

static agc_value builtin_des_ede3_cbc_encrypt(agc_vm *vm, agc_value *args, uint32_t span) {
  return des_ede3_cbc_value(vm, args, span, true);
}

static agc_value builtin_des_ede3_cbc_decrypt(agc_vm *vm, agc_value *args, uint32_t span) {
  return des_ede3_cbc_value(vm, args, span, false);
}

/* OpenSSL.CMAC.aes(key, data) and OpenSSL.CMAC.des_ede3(key, data): the full CMAC tag (NIST SP 800-38B) of the data, 16
   bytes for AES (the key size picks AES-128, -192 or -256) and 8 for Triple DES; a caller that needs a shorter MAC
   takes the first bytes, and checks a received tag with OpenSSL.HMAC.secure_compare. A wrong key length is an error
   Result. Cost and lock as digest_value. */
static agc_value cmac_value(agc_vm *vm, agc_value *args, uint32_t span, agc_cmac_cipher cipher) {
  size_t key_n, n;
  const uint8_t *key = agc_bytes_data(vm, args[0], &key_n);
  const uint8_t *data = agc_bytes_data(vm, args[1], &n);
  if (cipher == AGC_CMAC_AES && key_n != 16 && key_n != 24 && key_n != 32)
    return agc_error(vm, AGC_KIND_CRYPTO_KEY, "AES needs a key of 16, 24 or 32 bytes");
  if (cipher == AGC_CMAC_DES_EDE3 && key_n != 16 && key_n != 24)
    return agc_error(vm, AGC_KIND_CRYPTO_KEY, "Triple DES needs a key of 16 or 24 bytes");
  unsigned char tag[AGC_CMAC_MAX_BYTES];
  size_t len = cmac_compute(vm, cipher, key, key_n, data, n, tag, span);
  return agc_result_value(true, byte_value(tag, len));
}

static agc_value builtin_cmac_aes(agc_vm *vm, agc_value *args, uint32_t span) {
  return cmac_value(vm, args, span, AGC_CMAC_AES);
}

static agc_value builtin_cmac_des_ede3(agc_vm *vm, agc_value *args, uint32_t span) {
  return cmac_value(vm, args, span, AGC_CMAC_DES_EDE3);
}

/* Runs AES-256-GCM over the n bytes at data into out (agc_aes_256_gcm), whose sizes the caller checked, and returns
   false for a decrypt whose tag does not match; the adapter has then wiped out. A library failure stops the run. One
   of the libcrypto wrappers that vm/tools/tsan.supp names (see digest_compute). */
static __attribute__((noinline)) bool gcm_compute(agc_vm *vm, bool encrypt, const uint8_t *key, const uint8_t *iv,
                                                  const uint8_t *aad, size_t aad_n, const uint8_t *data, size_t n,
                                                  uint8_t *out, unsigned char tag[AGC_GCM_TAG_BYTES], uint32_t span) {
  agc_aead_status status = agc_aes_256_gcm(encrypt, key, iv, aad, aad_n, data, n, out, tag);
  if (status == AGC_AEAD_FAILED) agc_fail(vm, "RUNTIME-INTERNAL", "AES-256-GCM is not available", span);
  return status == AGC_AEAD_DONE;
}

/* OpenSSL.Cipher.aes_256_gcm_encrypt(key, iv, data, auth_data) and _decrypt: AES-256-GCM (OpenSSL's aes-256-gcm), the
   authenticated cipher. Encrypting gives the ciphertext with the 16-byte tag appended, the form Python's AESGCM, Go's
   Seal and WebCrypto give, so a caller cannot drop the tag; decrypting takes that form back and gives the plaintext
   only when the tag matches the key, IV, data and auth_data, else an error Result and never partial plaintext. A key
   that is not 32 bytes, an IV that is not 12 bytes, a decrypt input shorter than the tag or more than 2^36 - 32 bytes
   to encrypt is an error Result, checked before any work. Cost and lock as digest_value. */
static agc_value aes_256_gcm_value(agc_vm *vm, agc_value *args, uint32_t span, bool encrypt) {
  size_t key_n, iv_n, n, aad_n;
  const uint8_t *key = agc_bytes_data(vm, args[0], &key_n);
  const uint8_t *iv = agc_bytes_data(vm, args[1], &iv_n);
  const uint8_t *data = agc_bytes_data(vm, args[2], &n);
  const uint8_t *aad = agc_bytes_data(vm, args[3], &aad_n);
  if (key_n != AGC_GCM_KEY_BYTES) return agc_error(vm, AGC_KIND_CRYPTO_KEY, "AES-256-GCM needs a key of 32 bytes");
  if (iv_n != AGC_GCM_IV_BYTES) return agc_error(vm, AGC_KIND_ARGUMENT, "AES-256-GCM needs an iv of 12 bytes");
  if (!encrypt && n < AGC_GCM_TAG_BYTES)
    return agc_error(vm, AGC_KIND_ARGUMENT, "AES-256-GCM needs the ciphertext with its 16-byte tag at the end");
  size_t body = encrypt ? n : n - AGC_GCM_TAG_BYTES;
  if ((uint64_t)body > AGC_GCM_MAX_BYTES)
    return agc_error(vm, AGC_KIND_ARGUMENT, "AES-256-GCM takes at most 2^36 - 32 bytes per iv");
  if (encrypt) {
    /* The ciphertext and then the tag, written in place. */
    agc_bytes *out = agc_new_bytes(n + AGC_GCM_TAG_BYTES);
    (void)gcm_compute(vm, true, key, iv, aad, aad_n, data, n, out->data, out->data + n, span);
    return agc_result_value(true, agc_bytes_value(out));
  }
  unsigned char tag[AGC_GCM_TAG_BYTES];
  memcpy(tag, data + body, sizeof tag);
  agc_bytes *out = body ? agc_new_bytes(body) : NULL;
  if (!gcm_compute(vm, false, key, iv, aad, aad_n, data, body, out ? out->data : NULL, tag, span))
    return agc_error(vm, AGC_KIND_CRYPTO_AUTH, "AES-256-GCM: the tag does not match the key, iv, data and auth_data");
  return agc_result_value(true, agc_bytes_value(out ? out : agc_empty_bytes()));
}

static agc_value builtin_aes_256_gcm_encrypt(agc_vm *vm, agc_value *args, uint32_t span) {
  return aes_256_gcm_value(vm, args, span, true);
}

static agc_value builtin_aes_256_gcm_decrypt(agc_vm *vm, agc_value *args, uint32_t span) {
  return aes_256_gcm_value(vm, args, span, false);
}

/* The longest PEM text OpenSSL.RSA.public_encrypt_oaep reads: 64 KiB. The PEM of a 16384-bit key, the largest OpenSSL
   encrypts with, has under 3 KiB; the cap keeps a hostile text from feeding the decoder megabytes. */
#define RSA_MAX_PEM_BYTES ((size_t)65536)

/* Encrypts with RSA-OAEP into out (agc_rsa_oaep_encrypt), whose lengths the caller checked. One of the libcrypto
   wrappers that vm/tools/tsan.supp names (see digest_compute); its only callee is the adapter, so the caller stops the
   run on a library failure and the suppression covers no VM code. */
static __attribute__((noinline)) agc_rsa_status rsa_compute(const char *pem, size_t pem_n, const uint8_t *data,
                                                            size_t n, unsigned char out[AGC_RSA_MAX_BYTES],
                                                            size_t *len) {
  return agc_rsa_oaep_encrypt(pem, pem_n, data, n, out, len);
}

/* OpenSSL.RSA.public_encrypt_oaep(pem, data): Ruby's OpenSSL::PKey::RSA.new(pem).public_encrypt(data,
   PKCS1_OAEP_PADDING), RSA-OAEP with SHA-1 and MGF1-SHA-1, the padding that MySQL's caching_sha2_password asks for. The
   key is the PEM of an RSA public key (SubjectPublicKeyInfo or PKCS#1). Each call draws a new random OAEP seed, so the
   ciphertext differs every time; only the private key's owner can read it. A text over RSA_MAX_PEM_BYTES or that holds
   no PEM public key, a key that is not RSA, data longer than the key takes or a key that cannot encrypt
   (agc_rsa_status) is an error Result. The work is one public-key operation, bounded by the caps on the modulus (16384
   bits) and the exponent (64 bits); it runs without the shared lock, since it reads only its arguments. */
static agc_value builtin_rsa_public_encrypt_oaep(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_string *pem = agc_as_string(vm, args[0]);
  size_t n;
  const uint8_t *data = agc_bytes_data(vm, args[1], &n);
  if (pem->bytes > RSA_MAX_PEM_BYTES)
    return agc_error(vm, AGC_KIND_CRYPTO_KEY, "RSA: the PEM text has more than 65536 bytes");
  unsigned char out[AGC_RSA_MAX_BYTES];
  size_t len = 0;
  agc_rsa_status status = rsa_compute(pem->data, pem->bytes, data, n, out, &len);
  /* A library failure after the key checks (no memory, no random OAEP seed) stops the run, as for OpenSSL.Random and
     OpenSSL.Cipher. */
  if (status == AGC_RSA_FAILED) agc_fail(vm, "RUNTIME-INTERNAL", "RSA-OAEP is not available", span);
  switch (status) {
    case AGC_RSA_DONE: return agc_result_value(true, byte_value(out, len));
    case AGC_RSA_BAD_PEM: return agc_error(vm, AGC_KIND_CRYPTO_KEY, "RSA: the text holds no PEM public key");
    case AGC_RSA_NOT_RSA: return agc_error(vm, AGC_KIND_CRYPTO_KEY, "RSA: the public key is not an RSA key");
    case AGC_RSA_TOO_LONG: {
      char message[96];
      snprintf(message, sizeof message, "RSA: the data takes at most %zu bytes with this key", len);
      return agc_error(vm, AGC_KIND_ARGUMENT, message);
    }
    case AGC_RSA_BAD_KEY:
    case AGC_RSA_FAILED: break;
  }
  return agc_error(vm, AGC_KIND_CRYPTO_FAILED, "RSA: the key cannot encrypt");
}

/* The most bytes of a KDF password, salt or output: 1 MiB, the cap of the OpenSSL.Random counts. Real ones are tens of
   bytes, and it keeps the int lengths OpenSSL takes for the password and the salt far away. */
#define KDF_MAX_BYTES ((size_t)AGC_MAX_LIST_COUNT)
/* The most memory scrypt may take, 128 * r * (n + p + 2) bytes of native memory outside the GC: the default cap of
   OpenSSL 3's scrypt provider (1025 MiB), which n = 2^20 with r = 8 (RFC 7914 §12, the last vector) fits. */
#define SCRYPT_MAX_MEMORY ((uint64_t)1025 * 1024 * 1024)
/* A KDF runs on the compute pool (docs/vm/14-core-invariants.md §14.1), where neither --max-steps, a cancel nor a
   signal stops it once it started, and it holds one of that pool's threads (one per scheduler, shared with the
   `compute def` calls) meanwhile. So its work is capped before the call, so the worst valid call takes tens of seconds
   at most on one core: about 80 and 32 times the OWASP password storage figures (PBKDF2-HMAC-SHA256 with 600000
   iterations of one 32-byte block; scrypt with n = 2^17, r = 8, p = 1).
   PBKDF2's work is iterations * ceil(length / 32). scrypt's is r * p * (n + 16): each of the p lanes mixes n blocks of
   128 * r bytes, and PBKDF2 makes and reads each lane's block too, which costs about as much as 16 more blocks (a
   call with n = 2 and a large p measured about 9 block-times per lane). */
#define PBKDF2_MAX_WORK ((uint64_t)50000000)
#define SCRYPT_MAX_WORK ((uint64_t)1 << 25)

/* Derives out_n bytes into out (agc_pbkdf2_hmac_sha256 or agc_scrypt), whose parameters the caller checked; false
   when the library fails, and the adapter has then wiped out. One of the libcrypto wrappers that vm/tools/tsan.supp
   names (see digest_compute). */
static __attribute__((noinline)) bool kdf_compute(const kdf_params *kdf, const uint8_t *password, size_t password_n,
                                                  const uint8_t *salt, size_t salt_n, uint8_t *out, size_t out_n) {
  return kdf->scrypt
           ? agc_scrypt(password, password_n, salt, salt_n, kdf->n, kdf->r, kdf->p, SCRYPT_MAX_MEMORY, out, out_n)
           : agc_pbkdf2_hmac_sha256(password, password_n, salt, salt_n, kdf->iterations, out, out_n);
}

static void kdf_free(kdf_job *k) {
  agc_wipe(k->password, k->password_n);
  agc_wipe(k->key, k->key_n);
  free(k->password);
  free(k->salt);
  free(k->key);
  agc_heap_give(k->held);
  free(k);
}

static void kdf_work(void *data) {
  kdf_job *k = data;
  k->derived = kdf_compute(&k->kdf, k->password, k->password_n, k->salt, k->salt_n, k->key, k->key_n);
  k->ran = true;
}

/* On the scheduler that resumes the task, or between turns for a cancelled task, whose value is dropped (its work was
   skipped if it was still queued, so `derived` is false). A library failure fails the task (RUNTIME-INTERNAL), as when
   the call ran on the scheduler; a dropped value has no task to fail, so it gives Void. vm->in_turn tells the two
   apart, as compute_done in vm/ffi.c does. Work that never ran (the pool could not queue it) gives Void too: the
   caller, agc_io_finish, then fails the task with its own message. */
static agc_value kdf_done(agc_vm *vm, void *data, agc_value context) {
  (void)context;
  kdf_job *k = data;
  bool scrypt = k->kdf.scrypt, ran = k->ran, derived = k->derived;
  uint32_t span = k->span;
  agc_value result = agc_void();
  if (derived) {
    agc_bytes *out = agc_new_bytes(k->key_n);
    memcpy(out->data, k->key, k->key_n);
    result = agc_result_value(true, agc_bytes_value(out));
  }
  kdf_free(k);
  if (ran && !derived && vm->in_turn)
    agc_fail(vm, "RUNTIME-INTERNAL", scrypt ? "scrypt is not available" : "PBKDF2 is not available", span);
  return result;
}

static void kdf_drop(void *data) { kdf_free(data); }

/* Never reached: the job has no deadline and nothing else wakes the task, but agc_io_finish calls this half for an
   outcome that is still pending, so it fails the run as compute_expired in vm/ffi.c does. The job stays (the work may
   still use its data). */
static agc_value kdf_expired(agc_vm *vm, void *data, agc_value context) {
  (void)context;
  agc_fail(vm, "RUNTIME-INTERNAL", "a KDF call ended without its key", ((const kdf_job *)data)->span);
}

static const agc_io_kind kdf_io = {kdf_work, kdf_done, kdf_expired, kdf_drop, false, "kdf", NULL, false, NULL};

/* A malloc'd copy of the n bytes at data (NULL for none). */
static CC_OWNS uint8_t *kdf_copy(const uint8_t *data, size_t n) {
  if (!n) return NULL;
  uint8_t *copy = malloc(n);
  if (!copy) agc_out_of_memory();
  memcpy(copy, data, n);
  return copy;
}

/* The shared start of the KDF builtins: checks the password, salt and length (args 0, 1 and the last, at length_at),
   then derives the key on the compute pool with copies of the inputs, so the task parks and the other tasks of its
   scheduler run meanwhile; the job's done half gives the call's value. The fuzz driver (rt->no_files) starts no job,
   so it gets no further than the checks. */
static agc_value kdf_value(agc_vm *vm, agc_value *args, size_t length_at, const kdf_params *kdf, uint32_t span) {
  size_t password_n, salt_n;
  const uint8_t *password = agc_bytes_data(vm, args[0], &password_n);
  const uint8_t *salt = agc_bytes_data(vm, args[1], &salt_n);
  int64_t length = agc_as_int(vm, args[length_at]);
  if (password_n > KDF_MAX_BYTES || salt_n > KDF_MAX_BYTES)
    return agc_error(vm, AGC_KIND_ARGUMENT, "a KDF password and salt have at most 1048576 bytes each");
  if (length < 1 || (uint64_t)length > KDF_MAX_BYTES)
    return agc_error(vm, AGC_KIND_ARGUMENT, "a KDF length is 1 to 1048576 bytes");
  uint64_t blocks = ((uint64_t)length + AGC_SHA256_BYTES - 1) / AGC_SHA256_BYTES, rounds;
  if (!kdf->scrypt && (__builtin_mul_overflow(kdf->iterations, blocks, &rounds) || rounds > PBKDF2_MAX_WORK))
    return agc_error(vm, AGC_KIND_ARGUMENT,
                     "OpenSSL.KDF.pbkdf2_hmac_sha256 needs iterations * ceil(length / 32) of at most 50000000");
  if (vm->rt->no_files) agc_fail(vm, "RUNTIME-INTERNAL", "the thread pool is off in this run", span);
  agc_task_check_park(vm, "a callback of native code cannot wait for a KDF call", span);
  /* At most SCRYPT_MAX_MEMORY and three times KDF_MAX_BYTES, so the sum fits in a 32-bit size_t. */
  size_t held = kdf->memory + password_n + salt_n + (size_t)length;
  if (!agc_heap_try(held))
    return agc_error(vm, AGC_KIND_CRYPTO_FAILED,
                     held >= agc_heap_limit() ? "the key derivation needs more memory than --max-heap allows"
                                              : "the key derivation needs more memory than --max-heap leaves now");
  kdf_job *k = calloc(1, sizeof *k);
  if (!k) agc_out_of_memory();
  k->kdf = *kdf;
  k->span = span;
  k->held = held;
  k->key_n = (size_t)length;
  k->key = malloc(k->key_n);
  if (!k->key) agc_out_of_memory();
  k->password = kdf_copy(password, password_n);
  k->password_n = password_n;
  k->salt = kdf_copy(salt, salt_n);
  k->salt_n = salt_n;
  agc_io_compute(vm, &kdf_io, k, agc_void());
  return agc_void();
}

/* OpenSSL.KDF.pbkdf2_hmac_sha256(password, salt, iterations, length): PBKDF2 (RFC 8018 §5.2) with HMAC-SHA256, Ruby's
   OpenSSL::KDF.pbkdf2_hmac with hash "SHA256". iterations below 1, a length outside 1..1048576 or more work than
   PBKDF2_MAX_WORK is an error Result. No shared lock, as digest_value. */
static agc_value builtin_pbkdf2_hmac_sha256(agc_vm *vm, agc_value *args, uint32_t span) {
  int64_t iterations = agc_as_int(vm, args[2]);
  if (iterations < 1)
    return agc_error(vm, AGC_KIND_ARGUMENT, "OpenSSL.KDF.pbkdf2_hmac_sha256 needs at least 1 iteration");
  kdf_params kdf = {.iterations = (uint64_t)iterations};
  return kdf_value(vm, args, 3, &kdf, span);
}

/* OpenSSL.KDF.scrypt(password, salt, n, r, p, length): scrypt (RFC 7914), Ruby's OpenSSL::KDF.scrypt. n is a power of 2
   above 1 and below 2^(16 * r), r and p are at least 1 with r * p below 2^30, r * p * (n + 16) is at most
   SCRYPT_MAX_WORK,
   and the memory 128 * r * (n + p + 2) is at most SCRYPT_MAX_MEMORY; anything else is an error Result, checked
   before any work. No shared lock, as digest_value. */
static agc_value builtin_scrypt(agc_vm *vm, agc_value *args, uint32_t span) {
  int64_t n = agc_as_int(vm, args[2]), r = agc_as_int(vm, args[3]), p = agc_as_int(vm, args[4]);
  if (n < 2 || (n & (n - 1)) != 0)
    return agc_error(vm, AGC_KIND_ARGUMENT, "OpenSSL.KDF.scrypt needs n to be a power of 2 above 1");
  if (r < 1 || p < 1) return agc_error(vm, AGC_KIND_ARGUMENT, "OpenSSL.KDF.scrypt needs r and p of at least 1");
  if (p > ((1 << 30) - 1) / r) return agc_error(vm, AGC_KIND_ARGUMENT, "OpenSSL.KDF.scrypt needs r * p below 2^30");
  /* RFC 7914 §2: n < 2^(128 * r / 8). Only r <= 3 can meet it, since n fits in 63 bits. */
  if (r < 4 && (uint64_t)n >= (uint64_t)1 << (16 * r))
    return agc_error(vm, AGC_KIND_ARGUMENT, "OpenSSL.KDF.scrypt needs n below 2^(16 * r)");
  uint64_t lanes, memory, rounds;
  /* r * p is below 2^30, so only the product with n + 16 can overflow. */
  if (__builtin_add_overflow((uint64_t)n, (uint64_t)16, &rounds) ||
      __builtin_mul_overflow(rounds, (uint64_t)r * (uint64_t)p, &rounds) || rounds > SCRYPT_MAX_WORK)
    return agc_error(vm, AGC_KIND_ARGUMENT, "OpenSSL.KDF.scrypt needs r * p * (n + 16) of at most 2^25");
  bool big = __builtin_add_overflow((uint64_t)n, (uint64_t)p + 2, &lanes) ||
             __builtin_mul_overflow(lanes, (uint64_t)r * 128, &memory) || memory > SCRYPT_MAX_MEMORY;
  if (big)
    return agc_error(vm, AGC_KIND_ARGUMENT,
                     "OpenSSL.KDF.scrypt needs 128 * r * (n + p + 2) bytes of memory at most 1025 MiB");
  kdf_params kdf = {.scrypt = true, .n = (uint64_t)n, .r = (uint64_t)r, .p = (uint64_t)p, .memory = (size_t)memory};
  return kdf_value(vm, args, 5, &kdf, span);
}

/* The Digest and HMAC entries: one thin function per kind and output (bytes or hex) over digest_value and
   hmac_value. */
static agc_value builtin_md5(agc_vm *vm, agc_value *args, uint32_t span) {
  return digest_value(vm, args, span, AGC_DIGEST_MD5, false);
}

static agc_value builtin_md5_hexdigest(agc_vm *vm, agc_value *args, uint32_t span) {
  return digest_value(vm, args, span, AGC_DIGEST_MD5, true);
}

static agc_value builtin_sha1(agc_vm *vm, agc_value *args, uint32_t span) {
  return digest_value(vm, args, span, AGC_DIGEST_SHA1, false);
}

static agc_value builtin_sha1_hexdigest(agc_vm *vm, agc_value *args, uint32_t span) {
  return digest_value(vm, args, span, AGC_DIGEST_SHA1, true);
}

static agc_value builtin_sha256(agc_vm *vm, agc_value *args, uint32_t span) {
  return digest_value(vm, args, span, AGC_DIGEST_SHA256, false);
}

static agc_value builtin_sha256_hexdigest(agc_vm *vm, agc_value *args, uint32_t span) {
  return digest_value(vm, args, span, AGC_DIGEST_SHA256, true);
}

static agc_value builtin_sha512(agc_vm *vm, agc_value *args, uint32_t span) {
  return digest_value(vm, args, span, AGC_DIGEST_SHA512, false);
}

static agc_value builtin_sha512_hexdigest(agc_vm *vm, agc_value *args, uint32_t span) {
  return digest_value(vm, args, span, AGC_DIGEST_SHA512, true);
}

static agc_value builtin_hmac_sha256(agc_vm *vm, agc_value *args, uint32_t span) {
  return hmac_value(vm, args, span, AGC_DIGEST_SHA256, false);
}

static agc_value builtin_hmac_sha256_hexdigest(agc_vm *vm, agc_value *args, uint32_t span) {
  return hmac_value(vm, args, span, AGC_DIGEST_SHA256, true);
}

static agc_value builtin_hmac_sha512(agc_vm *vm, agc_value *args, uint32_t span) {
  return hmac_value(vm, args, span, AGC_DIGEST_SHA512, false);
}

static agc_value builtin_hmac_sha512_hexdigest(agc_vm *vm, agc_value *args, uint32_t span) {
  return hmac_value(vm, args, span, AGC_DIGEST_SHA512, true);
}

static agc_value pkey_value(agc_pkey *handle, void *key, agc_pkey_kind kind, bool has_private, size_t encoded_size) {
  handle->key = key;
  handle->release = agc_pkey_free;
  handle->algorithm = agc_pkey_kind_name(kind);
  handle->kind = (uint8_t)kind;
  handle->has_private = has_private;
  handle->encoded_size = encoded_size;
  return agc_pkey_value(handle);
}

/* Out-of-line libcrypto wrappers for OpenSSL.PKey (named in vm/tools/tsan.supp; see digest_compute). */
static __attribute__((noinline)) void *pkey_generate_compute(agc_pkey_kind kind, int rsa_bits) {
  return agc_pkey_generate(kind, rsa_bits);
}

static __attribute__((noinline)) void *pkey_from_raw_compute(agc_pkey_kind kind, bool is_private, const uint8_t *key,
                                                             size_t key_n) {
  return agc_pkey_from_raw(kind, is_private, key, key_n);
}

static __attribute__((noinline)) agc_pkey_pem_status pkey_from_pem_compute(const char *pem, size_t pem_n,
                                                                         void **out_key, agc_pkey_kind *out_kind,
                                                                         bool *out_has_private) {
  return agc_pkey_from_pem(pem, pem_n, out_key, out_kind, out_has_private);
}

static __attribute__((noinline)) void *pkey_to_public_compute(agc_vm *vm, const void *key, uint32_t span) {
  void *pub = agc_pkey_to_public(key);
  if (!pub) agc_fail(vm, "RUNTIME-INTERNAL", "public key extraction failed", span);
  return pub;
}

static __attribute__((noinline)) bool pkey_raw_export_compute(bool is_private, const void *key, unsigned char *out,
                                                              size_t *len) {
  return is_private ? agc_pkey_get_raw_private(key, out, len) : agc_pkey_get_raw_public(key, out, len);
}

static __attribute__((noinline)) bool pkey_to_pem_compute(const void *key, bool is_private, char **out, size_t *out_n) {
  return agc_pkey_to_pem(key, is_private, out, out_n);
}

static __attribute__((noinline)) size_t pkey_sign_compute(agc_vm *vm, const agc_pkey *k, agc_sig_hash hash, bool pss,
                                                          const uint8_t *data, size_t n,
                                                          unsigned char sig[AGC_PKEY_SIG_MAX_BYTES], uint32_t span) {
  size_t sig_n = 0;
  if (!agc_pkey_sign(k->key, (agc_pkey_kind)k->kind, hash, pss, data, n, sig, &sig_n))
    agc_fail(vm, "RUNTIME-INTERNAL", "OpenSSL signing failed", span);
  return sig_n;
}

static __attribute__((noinline)) bool pkey_verify_compute(agc_vm *vm, const agc_pkey *k, agc_sig_hash hash, bool pss,
                                                          const uint8_t *data, size_t n, const uint8_t *sig,
                                                          size_t sig_n, uint32_t span) {
  agc_sig_status status = agc_pkey_verify(k->key, (agc_pkey_kind)k->kind, hash, pss, data, n, sig, sig_n);
  if (status == AGC_SIG_FAILED) agc_fail(vm, "RUNTIME-INTERNAL", "OpenSSL verification failed", span);
  return status == AGC_SIG_VALID;
}

static __attribute__((noinline)) agc_derive_status pkey_derive_compute(const agc_pkey *k, const agc_pkey *peer,
                                                                       unsigned char secret[AGC_PKEY_SECRET_BYTES]) {
  return agc_pkey_derive(k->key, peer->key, (agc_pkey_kind)k->kind, secret);
}

static __attribute__((noinline)) agc_pkey_pem_status pkey_from_jwk_compute(agc_pkey_kind kind, bool is_private,
                                                                         const agc_jwk_numbers *numbers, void **key,
                                                                         size_t *size) {
  return agc_pkey_from_jwk(kind, is_private, numbers, key, size);
}

static __attribute__((noinline)) bool pkey_jwk_number_compute(const agc_pkey *k, agc_jwk_member m,
                                                              unsigned char out[AGC_JWK_NUMBER_MAX_BYTES],
                                                              size_t *len) {
  return agc_pkey_jwk_number(k->key, (agc_pkey_kind)k->kind, m, out, len);
}

static __attribute__((noinline)) bool ecdsa_der_to_raw_compute(const unsigned char *der, size_t der_n,
                                                               unsigned char raw[AGC_ECDSA_P256_RAW_BYTES]) {
  return agc_ecdsa_der_to_raw(der, der_n, raw);
}

static __attribute__((noinline)) bool ecdsa_raw_to_der_compute(const unsigned char raw[AGC_ECDSA_P256_RAW_BYTES],
                                                               unsigned char der[AGC_ECDSA_P256_SIG_MAX_BYTES],
                                                               size_t *der_n) {
  return agc_ecdsa_raw_to_der(raw, der, der_n);
}

/* True when alg is name, ASCII letters in any case. */
static bool alg_is(const agc_string *alg, const char *name) {
  size_t n = strlen(name);
  if (alg->bytes != n) return false;
  for (size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)alg->data[i];
    if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
    if (c != (unsigned char)name[i]) return false;
  }
  return true;
}

/* The kind of a raw key of alg: "Ed25519" or "X25519". */
static bool raw_kind(const agc_string *alg, agc_pkey_kind *kind) {
  if (alg_is(alg, "ed25519")) {
    *kind = AGC_PKEY_ED25519;
    return true;
  }
  if (alg_is(alg, "x25519")) {
    *kind = AGC_PKEY_X25519;
    return true;
  }
  return false;
}

/* The kind generate_key makes for alg: "Ed25519", "X25519", the P-256 curve by its Ruby name "prime256v1" or NIST
   "P-256", or "RSA". */
static bool generate_kind(const agc_string *alg, agc_pkey_kind *kind) {
  if (raw_kind(alg, kind)) return true;
  if (alg_is(alg, "prime256v1") || alg_is(alg, "p-256")) {
    *kind = AGC_PKEY_EC;
    return true;
  }
  if (alg_is(alg, "rsa")) {
    *kind = AGC_PKEY_RSA;
    return true;
  }
  return false;
}

static void rsa_keygen_work(void *data) {
  rsa_keygen_job *j = data;
  j->key = pkey_generate_compute(AGC_PKEY_RSA, j->bits);
  j->ran = true;
}

/* As kdf_done: a library failure fails the task when it runs in a turn; a dropped value or a job that never ran gives
   Void. */
static agc_value rsa_keygen_done(agc_vm *vm, void *data, agc_value context) {
  (void)context;
  rsa_keygen_job *j = data;
  bool ran = j->ran;
  void *key = j->key;
  uint32_t span = j->span;
  size_t size = (size_t)j->bits / 8;
  free(j);
  if (key) return agc_result_value(true, pkey_value(agc_pkey_new(), key, AGC_PKEY_RSA, true, size));
  if (ran && vm->in_turn) agc_fail(vm, "RUNTIME-INTERNAL", "OpenSSL key generation is not available", span);
  return agc_void();
}

static void rsa_keygen_drop(void *data) {
  rsa_keygen_job *j = data;
  agc_pkey_free(j->key);
  free(j);
}

/* Never reached, as kdf_expired. */
static agc_value rsa_keygen_expired(agc_vm *vm, void *data, agc_value context) {
  (void)context;
  agc_fail(vm, "RUNTIME-INTERNAL", "an RSA key generation ended without its key", ((const rsa_keygen_job *)data)->span);
}

static const agc_io_kind rsa_keygen_io = {
  rsa_keygen_work, rsa_keygen_done, rsa_keygen_expired, rsa_keygen_drop, false, "rsa-keygen", NULL, false, NULL};

/* OpenSSL.PKey.generate_key(algorithm, bits): generates a fresh private/public keypair handle; bits is the size of an
   RSA key, and another algorithm takes only its default (the call cannot tell it from no bits). */
static agc_value builtin_pkey_generate_key(agc_vm *vm, agc_value *args, uint32_t span) {
  agc_pkey_kind kind;
  if (!generate_kind(agc_as_string(vm, args[0]), &kind))
    return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: unsupported key algorithm");
  int64_t bits = agc_as_int(vm, args[1]);
  if (kind != AGC_PKEY_RSA) {
    if (bits != AGC_PKEY_RSA_MIN_BITS)
      return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: bits is for an RSA key only");
    void *key = pkey_generate_compute(kind, 0);
    if (!key) agc_fail(vm, "RUNTIME-INTERNAL", "OpenSSL key generation is not available", span);
    size_t size = kind == AGC_PKEY_EC       ? AGC_EC_P256_POINT_BYTES
                  : kind == AGC_PKEY_X25519 ? AGC_X25519_KEY_BYTES
                                            : AGC_ED25519_KEY_BYTES;
    return agc_result_value(true, pkey_value(agc_pkey_new(), key, kind, true, size));
  }
  if (bits < AGC_PKEY_RSA_MIN_BITS || bits > AGC_PKEY_RSA_MAX_BITS)
    return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: an RSA key has 2048 to 16384 bits");
  if (vm->rt->no_files) agc_fail(vm, "RUNTIME-INTERNAL", "the thread pool is off in this run", span);
  agc_task_check_park(vm, "a callback of native code cannot wait for an RSA key generation", span);
  rsa_keygen_job *j = calloc(1, sizeof *j);
  if (!j) agc_out_of_memory();
  j->bits = (int)bits;
  j->span = span;
  agc_io_compute(vm, &rsa_keygen_io, j, agc_void());
  return agc_void();
}

/* Imports raw private or public key bytes for algorithm into an OpenSSL.PKey handle. */
static agc_value pkey_from_raw_value(agc_vm *vm, agc_value alg_arg, agc_value key_arg, bool is_private, uint32_t span) {
  agc_pkey_kind kind;
  if (!raw_kind(agc_as_string(vm, alg_arg), &kind))
    return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: unsupported key algorithm");
  size_t n;
  const uint8_t *bytes = agc_bytes_data(vm, key_arg, &n);
  static const char *const wrong_size[2][2] = {
    {"Ed25519 public key must be 32 bytes", "Ed25519 private key must be 32 bytes"},
    {"X25519 public key must be 32 bytes", "X25519 private key must be 32 bytes"},
  };
  if (n != (kind == AGC_PKEY_X25519 ? AGC_X25519_KEY_BYTES : AGC_ED25519_KEY_BYTES))
    return agc_error(vm, AGC_KIND_CRYPTO_KEY, wrong_size[kind == AGC_PKEY_X25519][is_private]);
  agc_pkey *handle = agc_pkey_new();
  void *key = pkey_from_raw_compute(kind, is_private, bytes, n);
  if (!key) agc_fail(vm, "RUNTIME-INTERNAL", "OpenSSL raw key import is not available", span);
  return agc_result_value(true, pkey_value(handle, key, kind, is_private, n));
}

static agc_value builtin_pkey_new_raw_private_key(agc_vm *vm, agc_value *args, uint32_t span) {
  return pkey_from_raw_value(vm, args[0], args[1], true, span);
}

static agc_value builtin_pkey_new_raw_public_key(agc_vm *vm, agc_value *args, uint32_t span) {
  return pkey_from_raw_value(vm, args[0], args[1], false, span);
}

/* Imports an unencrypted PEM private key (PKCS#8) or public key (SPKI) into an OpenSSL.PKey handle. */
static agc_value builtin_pkey_read(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_string *pem = agc_as_string(vm, args[0]);
  if (pem->bytes > AGC_PKEY_MAX_PEM_BYTES)
    return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: the PEM text has more than 65536 bytes");
  if (pem->bytes == 0 || memchr(pem->data, '\0', pem->bytes) != NULL)
    return agc_error(vm, AGC_KIND_CRYPTO_KEY,
                     "OpenSSL.PKey: the text holds no PEM public key or unencrypted private key");
  agc_pkey *handle = agc_pkey_new();
  void *key = NULL;
  agc_pkey_kind kind = 0;
  bool is_private = false;
  switch (pkey_from_pem_compute(pem->data, pem->bytes, &key, &kind, &is_private)) {
    case AGC_PKEY_PEM_DONE: return agc_result_value(true, pkey_value(handle, key, kind, is_private, pem->bytes));
    case AGC_PKEY_PEM_BAD:
      return agc_error(vm, AGC_KIND_CRYPTO_KEY,
                       "OpenSSL.PKey: the text holds no PEM public key or unencrypted private key");
    case AGC_PKEY_PEM_UNSUPPORTED:
      return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: unsupported key algorithm");
    case AGC_PKEY_PEM_RSA_SIZE:
      return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: an RSA key has 2048 to 16384 bits");
    case AGC_PKEY_PEM_FAILED: agc_fail(vm, "RUNTIME-INTERNAL", "OpenSSL key decoder is not available", span);
  }
  return agc_error(vm, AGC_KIND_CRYPTO_FAILED, "OpenSSL.PKey: PEM import failed");
}

/* OpenSSL.PKey.public_key(key): returns a public-only handle with no private key material. */
static agc_value builtin_pkey_public_key(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_pkey *k = agc_as_pkey(vm, args[0]);
  agc_charge_bytes(vm, k->encoded_size);
  agc_pkey *handle = agc_pkey_new();
  return pkey_value(handle, pkey_to_public_compute(vm, k->key, span), (agc_pkey_kind)k->kind, false, k->encoded_size);
}

/* Exports raw private or public key bytes for raw-capable algorithms (Ed25519, X25519). */
static agc_value pkey_raw_export_value(agc_vm *vm, agc_value arg, bool is_private) {
  const agc_pkey *k = agc_as_pkey(vm, arg);
  if (is_private && !k->has_private)
    return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: the key has no private key");
  if (k->kind != AGC_PKEY_ED25519 && k->kind != AGC_PKEY_X25519)
    return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: this key type has no raw key bytes");
  unsigned char raw[AGC_ED25519_KEY_BYTES];
  size_t len = sizeof raw;
  if (!pkey_raw_export_compute(is_private, k->key, raw, &len)) {
    agc_wipe(raw, sizeof raw);
    return agc_error(vm, AGC_KIND_CRYPTO_FAILED, "OpenSSL.PKey: raw key export failed");
  }
  agc_bytes *out = agc_new_bytes(len);
  memcpy(out->data, raw, len);
  agc_wipe(raw, sizeof raw);
  return agc_result_value(true, agc_bytes_value(out));
}

static agc_value builtin_pkey_raw_private_key(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return pkey_raw_export_value(vm, args[0], true);
}

static agc_value builtin_pkey_raw_public_key(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return pkey_raw_export_value(vm, args[0], false);
}

/* Exports a key handle to unencrypted PKCS#8 PEM or SubjectPublicKeyInfo PEM. */
static agc_value pkey_to_pem_value(agc_vm *vm, agc_value arg, bool is_private) {
  const agc_pkey *k = agc_as_pkey(vm, arg);
  if (is_private && !k->has_private)
    return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: the key has no private key");
  agc_charge_bytes(vm, k->encoded_size);
  char *pem = NULL;
  size_t pem_n = 0;
  if (!pkey_to_pem_compute(k->key, is_private, &pem, &pem_n))
    return agc_error(vm, AGC_KIND_CRYPTO_FAILED, "OpenSSL.PKey: PEM export failed");
  agc_string *text = agc_new_string(pem_n, pem_n);
  memcpy(text->data, pem, pem_n);
  agc_pkey_pem_free(pem, pem_n, is_private);
  return agc_result_value(true, agc_string_value(text));
}

static agc_value builtin_pkey_private_to_pem(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return pkey_to_pem_value(vm, args[0], true);
}

static agc_value builtin_pkey_public_to_pem(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return pkey_to_pem_value(vm, args[0], false);
}

static agc_value builtin_pkey_algorithm(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  const agc_pkey *k = agc_as_pkey(vm, args[0]);
  size_t n = strlen(k->algorithm);
  return agc_string_value(agc_make_string(k->algorithm, n, n));
}

static agc_value builtin_pkey_private_q(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_bool(agc_as_pkey(vm, args[0])->has_private);
}

/* True when k signs: an Ed25519, EC or RSA key, and only RSA for PSS. */
static bool signs(const agc_pkey *k, bool pss) {
  return k->kind == AGC_PKEY_RSA || (!pss && (k->kind == AGC_PKEY_ED25519 || k->kind == AGC_PKEY_EC));
}

/* The hash of the digest: argument of a signature by k, at span: an RSA key takes "SHA256", "SHA384" or "SHA512" (any
   case), an EC P-256 key only its own "SHA256", and an Ed25519 key, which hashes the data itself, only "SHA256", the
   default the call cannot tell from no digest. Any other digest halts with RUNTIME-CRYPTO-DIGEST. */
static agc_sig_hash sig_hash(agc_vm *vm, const agc_pkey *k, agc_value digest, uint32_t span) {
  const agc_string *name = agc_as_string(vm, digest);
  if (alg_is(name, "sha256")) return AGC_SIG_SHA256;
  if (k->kind == AGC_PKEY_RSA) {
    if (alg_is(name, "sha384")) return AGC_SIG_SHA384;
    if (alg_is(name, "sha512")) return AGC_SIG_SHA512;
    agc_fail(vm, "RUNTIME-CRYPTO-DIGEST", "an RSA key signs with digest SHA256, SHA384 or SHA512", span);
  }
  agc_fail(vm, "RUNTIME-CRYPTO-DIGEST",
           k->kind == AGC_PKEY_EC ? "an EC P-256 key signs with digest SHA256 only"
                                  : "an Ed25519 key hashes the data itself: leave digest out",
           span);
}

/* key.sign(data, digest) and key.sign_pss(data, digest): an Ed25519 signature, ECDSA P-256 with SHA-256 in DER, or
   RSA with digest in PKCS#1 v1.5 or PSS. */
static agc_value pkey_sign_value(agc_vm *vm, agc_value *args, uint32_t span, bool pss) {
  const agc_pkey *k = agc_as_pkey(vm, args[0]);
  if (!signs(k, pss) || !k->has_private)
    agc_fail(vm, "RUNTIME-CRYPTO-KEY-TYPE",
             pss ? "OpenSSL.PKey.sign_pss needs an RSA private key"
                 : "OpenSSL.PKey.sign needs an Ed25519, EC or RSA private key",
             span + 1);
  agc_sig_hash hash = sig_hash(vm, k, args[2], span + 3);
  size_t n;
  const uint8_t *data = agc_bytes_data(vm, args[1], &n);
  unsigned char sig[AGC_PKEY_SIG_MAX_BYTES];
  size_t sig_n = pkey_sign_compute(vm, k, hash, pss, data, n, sig, span);
  return agc_bytes_value(agc_make_bytes(sig, sig_n));
}

static agc_value builtin_pkey_sign(agc_vm *vm, agc_value *args, uint32_t span) {
  return pkey_sign_value(vm, args, span, false);
}

static agc_value builtin_pkey_sign_pss(agc_vm *vm, agc_value *args, uint32_t span) {
  return pkey_sign_value(vm, args, span, true);
}

/* key.verify(signature, data, digest) and key.verify_pss: check a signature in the form the matching sign gives. */
static agc_value pkey_verify_value(agc_vm *vm, agc_value *args, uint32_t span, bool pss) {
  const agc_pkey *k = agc_as_pkey(vm, args[0]);
  if (!signs(k, pss))
    agc_fail(vm, "RUNTIME-CRYPTO-KEY-TYPE",
             pss ? "OpenSSL.PKey.verify_pss needs an RSA key" : "OpenSSL.PKey.verify needs an Ed25519, EC or RSA key",
             span + 1);
  agc_sig_hash hash = sig_hash(vm, k, args[3], span + 4);
  size_t data_n, sig_n;
  const uint8_t *sig = agc_bytes_data(vm, args[1], &sig_n);
  const uint8_t *data = agc_bytes_data(vm, args[2], &data_n);
  return agc_bool(pkey_verify_compute(vm, k, hash, pss, data, data_n, sig, sig_n, span));
}

static agc_value builtin_pkey_verify(agc_vm *vm, agc_value *args, uint32_t span) {
  return pkey_verify_value(vm, args, span, false);
}

static agc_value builtin_pkey_verify_pss(agc_vm *vm, agc_value *args, uint32_t span) {
  return pkey_verify_value(vm, args, span, true);
}

/* key.derive(peer): Ruby's OpenSSL::PKey#derive, the shared secret of an X25519 or EC P-256 private key and the
   public key of a peer of the same type. A low-order X25519 peer is a crypto.key error: it is the peer's input. */
static agc_value builtin_pkey_derive(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_pkey *k = agc_as_pkey(vm, args[0]);
  if ((k->kind != AGC_PKEY_X25519 && k->kind != AGC_PKEY_EC) || !k->has_private)
    agc_fail(vm, "RUNTIME-CRYPTO-KEY-TYPE", "OpenSSL.PKey.derive needs an X25519 or EC private key", span + 1);
  const agc_pkey *peer = agc_as_pkey(vm, args[1]);
  if (peer->kind != k->kind)
    agc_fail(vm, "RUNTIME-CRYPTO-KEY-TYPE",
             k->kind == AGC_PKEY_X25519 ? "the peer of an X25519 key must be an X25519 key"
                                        : "the peer of an EC key must be an EC P-256 key",
             span + 2);
  unsigned char secret[AGC_PKEY_SECRET_BYTES];
  agc_derive_status status = pkey_derive_compute(k, peer, secret);
  if (status == AGC_DERIVE_LOW_ORDER)
    return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: the peer key is a low-order point");
  if (status != AGC_DERIVE_DONE) agc_fail(vm, "RUNTIME-INTERNAL", "OpenSSL key derivation failed", span);
  agc_value shared = agc_bytes_value(agc_make_bytes(secret, sizeof secret));
  agc_wipe(secret, sizeof secret);
  return agc_result_value(true, shared);
}

/* The JWK member names of the agc_jwk_member numbers. */
static const char *const jwk_names[AGC_JWK_MEMBERS] = {
  [AGC_JWK_N] = "n", [AGC_JWK_E] = "e", [AGC_JWK_X] = "x",   [AGC_JWK_Y] = "y",   [AGC_JWK_D] = "d",
  [AGC_JWK_P] = "p", [AGC_JWK_Q] = "q", [AGC_JWK_DP] = "dp", [AGC_JWK_DQ] = "dq", [AGC_JWK_QI] = "qi"};

#define JWK_HAS(m) (1u << (m))
#define JWK_RSA_PRIVATE                                                                                              \
  (JWK_HAS(AGC_JWK_N) | JWK_HAS(AGC_JWK_E) | JWK_HAS(AGC_JWK_D) | JWK_HAS(AGC_JWK_P) | JWK_HAS(AGC_JWK_Q) |         \
   JWK_HAS(AGC_JWK_DP) | JWK_HAS(AGC_JWK_DQ) | JWK_HAS(AGC_JWK_QI))

/* The JWK forms by key kind (jwk_form). */
static const jwk_form jwk_forms[] = {
  {AGC_PKEY_ED25519, "OKP", "Ed25519", {"EdDSA", "Ed25519"}, JWK_HAS(AGC_JWK_X), JWK_HAS(AGC_JWK_X) | JWK_HAS(AGC_JWK_D)},
  {AGC_PKEY_X25519,
   "OKP",
   "X25519",
   {"ECDH-ES", "ECDH-ES+A128KW", "ECDH-ES+A192KW", "ECDH-ES+A256KW"},
   JWK_HAS(AGC_JWK_X),
   JWK_HAS(AGC_JWK_X) | JWK_HAS(AGC_JWK_D)},
  {AGC_PKEY_EC,
   "EC",
   "P-256",
   {"ES256", "ECDH-ES", "ECDH-ES+A128KW", "ECDH-ES+A192KW", "ECDH-ES+A256KW"},
   JWK_HAS(AGC_JWK_X) | JWK_HAS(AGC_JWK_Y),
   JWK_HAS(AGC_JWK_X) | JWK_HAS(AGC_JWK_Y) | JWK_HAS(AGC_JWK_D)},
  {AGC_PKEY_RSA,
   "RSA",
   NULL,
   {"RS256", "RS384", "RS512", "PS256", "PS384", "PS512", "RSA-OAEP", "RSA-OAEP-256"},
   JWK_HAS(AGC_JWK_N) | JWK_HAS(AGC_JWK_E),
   JWK_RSA_PRIVATE},
};

static bool text_is(const agc_string *s, const char *text) {
  return s && s->bytes == strlen(text) && memcmp(s->data, text, s->bytes) == 0;
}

/* The member name of the JSON object j, or NULL. */
static const agc_json_member *jwk_member(const agc_json *j, const char *name) {
  size_t n = strlen(name);
  return agc_json_find(j, agc_make_string(name, n, n));
}

/* The string of the member name of j, or NULL when j has no such member or it is not a string. */
static const agc_string *jwk_text(agc_vm *vm, const agc_json *j, const char *name) {
  const agc_json_member *m = jwk_member(j, name);
  const agc_json *v = m ? agc_as_json(vm, m->value) : NULL;
  return v && v->kind == AGC_JSON_STRING ? agc_as_string(vm, v->scalar) : NULL;
}

/* The form of kty and crv (RSA has no crv), compared case by case as RFC 7517 §4.1 asks, or NULL. */
static const jwk_form *jwk_form_of(const agc_string *kty, const agc_string *crv) {
  for (size_t i = 0; i < sizeof jwk_forms / sizeof jwk_forms[0]; i++) {
    const jwk_form *f = &jwk_forms[i];
    if (text_is(kty, f->kty) && (!f->crv || text_is(crv, f->crv))) return f;
  }
  return NULL;
}

static bool jwk_alg_fits(const jwk_form *f, const agc_string *alg) {
  for (size_t i = 0; i < sizeof f->algs / sizeof f->algs[0] && f->algs[i]; i++)
    if (text_is(alg, f->algs[i])) return true;
  return false;
}

/* The bytes of a JWK number in base64url with no padding (RFC 7515 §2), into out of max bytes, or SIZE_MAX for empty
   text, another alphabet, padding, spare bits that are not zero or more than max bytes. */
static size_t jwk_decode(const agc_string *s, uint8_t *out, size_t max) {
  size_t n = s->bytes, rest = n % 4, whole = n - rest;
  if (n == 0 || rest == 1 || agc_size_add(whole / 4 * 3, rest ? rest - 1 : 0) > max) return SIZE_MAX;
  for (size_t i = 0; i < n; i++) {
    uint8_t c = (uint8_t)s->data[i];
    if (c == '+' || c == '/' || b64_digit(c, true) < 0) return SIZE_MAX;
  }
  size_t got = b64_strict((const uint8_t *)s->data, whole, true, out);
  if (got == SIZE_MAX || rest == 0) return got;
  uint8_t last[4] = {'=', '=', '=', '='};
  memcpy(last, s->data + whole, rest);
  size_t tail = b64_strict(last, 4, true, out + got);
  return tail == SIZE_MAX ? SIZE_MAX : got + tail;
}

/* OpenSSL.PKey.from_jwk(jwk): a key handle from a JWK (RFC 7517) of an Ed25519, X25519, EC P-256 or RSA key, private
   when it has "d". The kty, the crv and an alg the JWK gives must be those of a key the handle holds; other members
   (kid, use, key_ops) are not read. The numbers are decoded into one malloc'd block, wiped before it is freed. */
static agc_value builtin_pkey_from_jwk(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_json *j = agc_as_json(vm, args[0]);
  if (j->kind != AGC_JSON_OBJECT) return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: a JWK is a JSON object");
  const jwk_form *form = jwk_form_of(jwk_text(vm, j, "kty"), jwk_text(vm, j, "crv"));
  if (!form || jwk_member(j, "oth"))
    return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: unsupported JWK kty or crv");
  if (jwk_member(j, "alg") && !jwk_alg_fits(form, jwk_text(vm, j, "alg")))
    return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: the JWK alg does not fit its key");
  bool is_private = jwk_member(j, "d") != NULL;
  uint32_t wanted = is_private ? form->private_numbers : form->public_numbers;
  const agc_string *texts[AGC_JWK_MEMBERS] = {NULL};
  size_t text_bytes = 0;
  for (int m = 0; m < AGC_JWK_MEMBERS; m++) {
    if (!(wanted & JWK_HAS(m))) continue;
    texts[m] = jwk_text(vm, j, jwk_names[m]);
    if (!texts[m]) return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: a JWK member is missing or not a string");
    text_bytes = agc_size_add(text_bytes, texts[m]->bytes);
  }
  agc_charge_bytes(vm, text_bytes);
  const size_t block_n = (size_t)AGC_JWK_MEMBERS * AGC_JWK_NUMBER_MAX_BYTES;
  uint8_t *block = malloc(block_n);
  if (!block) agc_out_of_memory();
  agc_jwk_numbers numbers = {{NULL}, {0}};
  bool decoded = true;
  for (int m = 0; m < AGC_JWK_MEMBERS && decoded; m++) {
    if (!texts[m]) continue;
    uint8_t *slot = block + (size_t)m * AGC_JWK_NUMBER_MAX_BYTES;
    numbers.n[m] = jwk_decode(texts[m], slot, AGC_JWK_NUMBER_MAX_BYTES);
    numbers.data[m] = slot;
    decoded = numbers.n[m] != SIZE_MAX;
  }
  void *key = NULL;
  size_t size = 0;
  agc_pkey_pem_status status =
    decoded ? pkey_from_jwk_compute(form->kind, is_private, &numbers, &key, &size) : AGC_PKEY_PEM_BAD;
  agc_wipe(block, block_n);
  free(block);
  switch (status) {
    case AGC_PKEY_PEM_DONE: return agc_result_value(true, pkey_value(agc_pkey_new(), key, form->kind, is_private, size));
    case AGC_PKEY_PEM_BAD: return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: the JWK does not hold a valid key");
    case AGC_PKEY_PEM_UNSUPPORTED: return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: unsupported JWK kty or crv");
    case AGC_PKEY_PEM_RSA_SIZE:
      return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: an RSA key has 2048 to 16384 bits");
    case AGC_PKEY_PEM_FAILED: break;
  }
  agc_fail(vm, "RUNTIME-INTERNAL", "OpenSSL key import is not available", span);
}

static agc_value json_text(const char *text) {
  size_t n = strlen(text);
  return agc_json_leaf(AGC_JSON_STRING, agc_string_value(agc_make_string(text, n, n)));
}

/* key.public_to_jwk and key.private_to_jwk: the JWK of the key as a JSON object, with kty, crv (not for RSA) and the
   numbers of the key's public or private form in base64url (RFC 7518 §6, RFC 8037 §2). No alg: an RSA key signs under
   several. Each number is wiped from the stack once it is text. */
static agc_value pkey_to_jwk_value(agc_vm *vm, agc_value arg, bool is_private) {
  const agc_pkey *k = agc_as_pkey(vm, arg);
  if (is_private && !k->has_private)
    return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: the key has no private key");
  const jwk_form *form = NULL;
  for (size_t i = 0; i < sizeof jwk_forms / sizeof jwk_forms[0]; i++)
    if (jwk_forms[i].kind == (agc_pkey_kind)k->kind) form = &jwk_forms[i];
  if (!form) return agc_error(vm, AGC_KIND_CRYPTO_KEY, "OpenSSL.PKey: this key type has no JWK");
  agc_charge_bytes(vm, k->encoded_size);
  agc_json_member *members = agc_alloc((2 + AGC_JWK_MEMBERS) * sizeof *members);
  size_t count = 0;
  members[count++] = agc_json_pair("kty", json_text(form->kty));
  if (form->crv) members[count++] = agc_json_pair("crv", json_text(form->crv));
  uint32_t numbers = is_private ? form->private_numbers : form->public_numbers;
  unsigned char number[AGC_JWK_NUMBER_MAX_BYTES];
  for (int m = 0; m < AGC_JWK_MEMBERS; m++) {
    if (!(numbers & JWK_HAS(m))) continue;
    size_t len = 0;
    if (!pkey_jwk_number_compute(k, (agc_jwk_member)m, number, &len)) {
      agc_wipe(number, sizeof number);
      return agc_error(vm, AGC_KIND_CRYPTO_FAILED, "OpenSSL.PKey: JWK export failed");
    }
    agc_value text = b64_encode(vm, number, len, b64_urlsafe, false, false);
    agc_wipe(number, len);
    members[count++] = agc_json_pair(jwk_names[m], agc_json_leaf(AGC_JSON_STRING, text));
  }
  return agc_result_value(true, agc_json_object(members, count));
}

static agc_value builtin_pkey_public_to_jwk(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return pkey_to_jwk_value(vm, args[0], false);
}

static agc_value builtin_pkey_private_to_jwk(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return pkey_to_jwk_value(vm, args[0], true);
}

/* key.sign_jws(data): ECDSA P-256 with SHA-256 in the raw r||s form of JWS ES256 (RFC 7518 §3.4), from the DER
   signature OpenSSL makes. */
static agc_value builtin_pkey_sign_jws(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_pkey *k = agc_as_pkey(vm, args[0]);
  if (k->kind != AGC_PKEY_EC || !k->has_private)
    agc_fail(vm, "RUNTIME-CRYPTO-KEY-TYPE", "OpenSSL.PKey.sign_jws needs an EC private key", span + 1);
  size_t n;
  const uint8_t *data = agc_bytes_data(vm, args[1], &n);
  unsigned char der[AGC_PKEY_SIG_MAX_BYTES], raw[AGC_ECDSA_P256_RAW_BYTES];
  size_t der_n = pkey_sign_compute(vm, k, AGC_SIG_SHA256, false, data, n, der, span);
  if (!ecdsa_der_to_raw_compute(der, der_n, raw)) agc_fail(vm, "RUNTIME-INTERNAL", "OpenSSL signing failed", span);
  return agc_bytes_value(agc_make_bytes(raw, sizeof raw));
}

/* key.verify_jws(signature, data): checks a raw r||s ES256 signature; one of another length is false. */
static agc_value builtin_pkey_verify_jws(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_pkey *k = agc_as_pkey(vm, args[0]);
  if (k->kind != AGC_PKEY_EC)
    agc_fail(vm, "RUNTIME-CRYPTO-KEY-TYPE", "OpenSSL.PKey.verify_jws needs an EC key", span + 1);
  size_t sig_n, data_n;
  const uint8_t *sig = agc_bytes_data(vm, args[1], &sig_n);
  const uint8_t *data = agc_bytes_data(vm, args[2], &data_n);
  if (sig_n != AGC_ECDSA_P256_RAW_BYTES) return agc_bool(false);
  unsigned char der[AGC_ECDSA_P256_SIG_MAX_BYTES];
  size_t der_n = 0;
  if (!ecdsa_raw_to_der_compute(sig, der, &der_n))
    agc_fail(vm, "RUNTIME-INTERNAL", "OpenSSL verification failed", span);
  return agc_bool(pkey_verify_compute(vm, k, AGC_SIG_SHA256, false, data, data_n, der, der_n, span));
}

const agc_builtin agc_crypto_builtins[] = {
  {"OpenSSL.Random.hex", 1, builtin_random_hex, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.Random.uuid", 0, builtin_random_uuid, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"OpenSSL.Digest.md5.bytes", 1, builtin_md5, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.Digest.md5_hexdigest.bytes", 1, builtin_md5_hexdigest, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.Digest.sha1.bytes", 1, builtin_sha1, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.Digest.sha1_hexdigest.bytes", 1, builtin_sha1_hexdigest, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false,
   false, false},
  {"OpenSSL.Digest.sha256.bytes", 1, builtin_sha256, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.Digest.sha256_hexdigest.bytes", 1, builtin_sha256_hexdigest, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false,
   false, false},
  {"OpenSSL.Digest.sha512.bytes", 1, builtin_sha512, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.Digest.sha512_hexdigest.bytes", 1, builtin_sha512_hexdigest, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false,
   false, false},
  {"Base64.encode64.bytes", 1, builtin_encode64, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Base64.strict_encode64.bytes", 1, builtin_strict_encode64, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Base64.urlsafe_encode64.bytes", 2, builtin_urlsafe_encode64, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Base64.decode64.bytes", 1, builtin_decode64, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Base64.strict_decode64.bytes", 1, builtin_strict_decode64, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Base64.urlsafe_decode64.bytes", 1, builtin_urlsafe_decode64, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.Digest.hexencode.bytes", 1, builtin_hexencode, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.Digest.hexdecode.bytes", 1, builtin_hexdecode, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.HMAC.sha256.bytes", 2, builtin_hmac_sha256, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.HMAC.sha256_hexdigest.bytes", 2, builtin_hmac_sha256_hexdigest, AGC_NATIVE_NONE, AGC_COST_SIZE, false,
   false, false, false},
  {"OpenSSL.HMAC.sha512.bytes", 2, builtin_hmac_sha512, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.HMAC.sha512_hexdigest.bytes", 2, builtin_hmac_sha512_hexdigest, AGC_NATIVE_NONE, AGC_COST_SIZE, false,
   false, false, false},
  {"OpenSSL.Random.random_bytes.bytes", 1, builtin_random_bytes, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.HMAC.secure_compare.bytes", 2, builtin_secure_compare, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.Cipher.des_ede3_cbc_encrypt", 3, builtin_des_ede3_cbc_encrypt, AGC_NATIVE_NONE, AGC_COST_SIZE, false,
   false, false, false},
  {"OpenSSL.Cipher.des_ede3_cbc_decrypt", 3, builtin_des_ede3_cbc_decrypt, AGC_NATIVE_NONE, AGC_COST_SIZE, false,
   false, false, false},
  {"OpenSSL.CMAC.aes", 2, builtin_cmac_aes, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.CMAC.des_ede3", 2, builtin_cmac_des_ede3, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.Cipher.aes_256_gcm_encrypt", 4, builtin_aes_256_gcm_encrypt, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false,
   false, false},
  {"OpenSSL.Cipher.aes_256_gcm_decrypt", 4, builtin_aes_256_gcm_decrypt, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false,
   false, false},
  {"OpenSSL.KDF.pbkdf2_hmac_sha256", 4, builtin_pbkdf2_hmac_sha256, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false,
   false, false},
  {"OpenSSL.KDF.scrypt", 6, builtin_scrypt, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.RSA.public_encrypt_oaep", 2, builtin_rsa_public_encrypt_oaep, AGC_NATIVE_NONE, AGC_COST_SIZE, false,
   false, false, false},
  {"OpenSSL.PKey.generate_key", 2, builtin_pkey_generate_key, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"OpenSSL.PKey.new_raw_private_key", 2, builtin_pkey_new_raw_private_key, AGC_NATIVE_NONE, AGC_COST_NONE, false, false,
   false, false},
  {"OpenSSL.PKey.new_raw_public_key", 2, builtin_pkey_new_raw_public_key, AGC_NATIVE_NONE, AGC_COST_NONE, false, false,
   false, false},
  {"OpenSSL.PKey.read", 1, builtin_pkey_read, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.PKey.public_key", 1, builtin_pkey_public_key, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"OpenSSL.PKey.raw_private_key", 1, builtin_pkey_raw_private_key, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false,
   false},
  {"OpenSSL.PKey.raw_public_key", 1, builtin_pkey_raw_public_key, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false,
   false},
  {"OpenSSL.PKey.private_to_pem", 1, builtin_pkey_private_to_pem, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false,
   false},
  {"OpenSSL.PKey.public_to_pem", 1, builtin_pkey_public_to_pem, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false,
   false},
  {"OpenSSL.PKey.algorithm", 1, builtin_pkey_algorithm, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"OpenSSL.PKey.private?", 1, builtin_pkey_private_q, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"OpenSSL.PKey.sign", 3, builtin_pkey_sign, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.PKey.sign_pss", 3, builtin_pkey_sign_pss, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.PKey.verify", 4, builtin_pkey_verify, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.PKey.verify_pss", 4, builtin_pkey_verify_pss, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.PKey.derive", 2, builtin_pkey_derive, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.PKey.from_jwk", 1, builtin_pkey_from_jwk, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"OpenSSL.PKey.public_to_jwk", 1, builtin_pkey_public_to_jwk, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false,
   false},
  {"OpenSSL.PKey.private_to_jwk", 1, builtin_pkey_private_to_jwk, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false,
   false},
  {"OpenSSL.PKey.sign_jws", 2, builtin_pkey_sign_jws, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"OpenSSL.PKey.verify_jws", 3, builtin_pkey_verify_jws, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
};

const size_t agc_crypto_builtin_count = sizeof agc_crypto_builtins / sizeof agc_crypto_builtins[0];
