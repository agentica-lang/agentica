/*
 * OpenSSL.PKey opaque handles, Ed25519 and ECDSA P-256 builtins: raw and PEM import/export,
 * public key extraction, signing, verification, wrong-type diagnostics,
 * secret-free inspect forms, and GC finalization.
 */
#include "../core.h"
#include "../digest.h"
#include "../services.h"
#include "builtin_test.h"
#include "test_support.h"

#include <assert.h>
#include <string.h>
#include <uv.h>

static agc_vm vm;

static agc_value bytes_val(const void *data, size_t len) {
  return agc_bytes_value(agc_make_bytes((const uint8_t *)data, len));
}

static agc_value pkey_call(const char *name, uint32_t arity, agc_value *args) {
  return agc_test_call_row(&vm, name, arity, args);
}

static void str_is(const agc_string *s, const char *expected) {
  size_t len = strlen(expected);
  assert(s->bytes == len && memcmp(s->data, expected, len) == 0);
}

/* RFC 8032 §7.1 TEST 1: empty message, verified by signing and verifying through OpenSSL. */
static const uint8_t rfc8032_tv1_priv[32] = {
  0x9d, 0x61, 0xb1, 0x9d, 0xef, 0xfd, 0x5a, 0x60, 0xba, 0x84, 0x4a, 0xf4, 0x92, 0xec, 0x2c, 0xc4,
  0x44, 0x49, 0xc5, 0x69, 0x7b, 0x32, 0x69, 0x19, 0x70, 0x3b, 0xac, 0x03, 0x1c, 0xae, 0x7f, 0x60,
};
static const uint8_t rfc8032_tv1_pub[32] = {
  0xd7, 0x5a, 0x98, 0x01, 0x82, 0xb1, 0x0a, 0xb7, 0xd5, 0x4b, 0xfe, 0xd3, 0xc9, 0x64, 0x07, 0x3a,
  0x0e, 0xe1, 0x72, 0xf3, 0xda, 0xa6, 0x23, 0x25, 0xaf, 0x02, 0x1a, 0x68, 0xf7, 0x07, 0x51, 0x1a,
};
static const uint8_t rfc8032_tv1_sig[64] = {
  0xe5, 0x56, 0x43, 0x00, 0xc3, 0x60, 0xac, 0x72, 0x90, 0x86, 0xe2, 0xcc, 0x80, 0x6e, 0x82, 0x8a,
  0x84, 0x87, 0x7f, 0x1e, 0xb8, 0xe5, 0xd9, 0x74, 0xd8, 0x73, 0xe0, 0x65, 0x22, 0x49, 0x01, 0x55,
  0x5f, 0xb8, 0x82, 0x15, 0x90, 0xa3, 0x3b, 0xac, 0xc6, 0x1e, 0x39, 0x70, 0x1c, 0xf9, 0xb4, 0x6b,
  0xd2, 0x5b, 0xf5, 0xf0, 0x59, 0x5b, 0xbe, 0x24, 0x65, 0x51, 0x41, 0x43, 0x8e, 0x7a, 0x10, 0x0b,
};

static const char ec_public_pem[] =
  "-----BEGIN PUBLIC KEY-----\n"
  "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAE8jYY7B3cBYRjm9JF+IwdZzSlAkB2\n"
  "n+Wp2aTddxxDUnM7mgQ6btekhuBpxfVQ+5IW/C6Kf7Jx95klnHC4+kGPIg==\n"
  "-----END PUBLIC KEY-----\n";

static const char ec_private_pem[] =
  "-----BEGIN PRIVATE KEY-----\n"
  "MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQg87Ngr4zVVZKIIi1z\n"
  "qEFFjiyoPZ+IZao3MjyGjf50f1mhRANCAATyNhjsHdwFhGOb0kX4jB1nNKUCQHaf\n"
  "5anZpN13HENSczuaBDpu16SG4GnF9VD7khb8Lop/snH3mSWccLj6QY8i\n"
  "-----END PRIVATE KEY-----\n";

static const char rsa_public_pem[] =
  "-----BEGIN PUBLIC KEY-----\n"
  "MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAs1ZCN9Wxre/bu7dwEeju\n"
  "bBLygVJkUck+jMQuh8glJPrdzdDsmANl87e/f2/AC2+hmGVaXDCQhORyMBqRT0NW\n"
  "NhdqwGviyW+lp3h6494ioX3HPTXyoauDWT4Ur2CKaetLO0iH/54vGQGyKGsKxCdD\n"
  "kGV6hiftn3LKzq3rQ2k4lPEbam2V4SppaSG/d7iR/l4qVzKbPbIa3QqK75JI+PbI\n"
  "rj5O9zKgeWS1VCVLMjp5GmUH3blNqbMo4bqm8uEBwD0R4/XgksAyV/xwDn/YUGm5\n"
  "Ge3bi1fuS5ec3N0d6Nym9ueD1PV/s8luy+YYpBxw6d1o5fN/rA+crcKQf4xyquRS\n"
  "kQIDAQAB\n"
  "-----END PUBLIC KEY-----\n";

static const char p384_public_pem[] =
  "-----BEGIN PUBLIC KEY-----\n"
  "MHYwEAYHKoZIzj0CAQYFK4EEACIDYgAEHaWEBxIuE5HdeYDbPT/w3egG/8x0Ua+h\n"
  "8st+ipLaOnuzqLJCkKPWyoUJv2FT81Jzft5F2EqEjDHWHfvpzURmhYg2ry/QjZoE\n"
  "QxZAQzWxq+Gm6rnDft+NDqgGGNzxmCWU\n"
  "-----END PUBLIC KEY-----\n";

/* Encrypted PKCS#8 PEM: rejected without asking for a passphrase. */
static const char encrypted_pem[] =
  "-----BEGIN ENCRYPTED PRIVATE KEY-----\n"
  "MIIFHDBOBgkqhkiG9w0BBQ0wQTApBgkqhkiG9w0BBQwwHAQIwQ3mP5B0B6oCAggA\n"
  "MAwGCCqGSIb3DQIJBQAwFAYIKoZIhvcNAwcECAwAAAAAAAAAAAAAAAAAAAAA\n"
  "-----END ENCRYPTED PRIVATE KEY-----\n";

static void test_rfc8032_and_raw_roundtrip(void) {
  agc_value alg = agc_test_str("Ed25519");
  agc_value priv_args[2] = {alg, bytes_val(rfc8032_tv1_priv, sizeof rfc8032_tv1_priv)};
  const agc_result *priv_r = agc_as_result(&vm, pkey_call("OpenSSL.PKey.new_raw_private_key", 2, priv_args));
  assert(priv_r->ok);
  agc_value priv = priv_r->value;
  str_is(agc_as_string(&vm, pkey_call("OpenSSL.PKey.algorithm", 1, &priv)), "Ed25519");
  assert(agc_as_bool(&vm, pkey_call("OpenSSL.PKey.private?", 1, &priv)));

  const agc_result *got_priv = agc_as_result(&vm, pkey_call("OpenSSL.PKey.raw_private_key", 1, &priv));
  assert(got_priv->ok);
  const agc_bytes *priv_b = agc_as_bytes(&vm, got_priv->value);
  assert(priv_b->len == 32 && memcmp(priv_b->data, rfc8032_tv1_priv, 32) == 0);

  const agc_result *got_pub = agc_as_result(&vm, pkey_call("OpenSSL.PKey.raw_public_key", 1, &priv));
  assert(got_pub->ok);
  const agc_bytes *pub_b = agc_as_bytes(&vm, got_pub->value);
  assert(pub_b->len == 32 && memcmp(pub_b->data, rfc8032_tv1_pub, 32) == 0);

  agc_value sign_args[2] = {priv, bytes_val("", 0)};
  agc_value sig = pkey_call("OpenSSL.PKey.sign", 2, sign_args);
  const agc_bytes *sig_b = agc_as_bytes(&vm, sig);
  assert(sig_b->len == 64 && memcmp(sig_b->data, rfc8032_tv1_sig, 64) == 0);

  agc_value pub = pkey_call("OpenSSL.PKey.public_key", 1, &priv);
  assert(!agc_as_bool(&vm, pkey_call("OpenSSL.PKey.private?", 1, &pub)));
  str_is(agc_as_string(&vm, pkey_call("OpenSSL.PKey.algorithm", 1, &pub)), "Ed25519");
  assert(!agc_as_result(&vm, pkey_call("OpenSSL.PKey.raw_private_key", 1, &pub))->ok);
  assert(!agc_as_result(&vm, pkey_call("OpenSSL.PKey.private_to_pem", 1, &pub))->ok);

  agc_value ver_args[3] = {pub, sig, bytes_val("", 0)};
  assert(agc_as_bool(&vm, pkey_call("OpenSSL.PKey.verify", 3, ver_args)));
  ver_args[0] = priv;
  assert(agc_as_bool(&vm, pkey_call("OpenSSL.PKey.verify", 3, ver_args)));

  /* Wrong message, wrong signature byte, wrong signature length, and S >= L (0xFF...) all give false. */
  ver_args[0] = pub;
  ver_args[2] = bytes_val("x", 1);
  assert(!agc_as_bool(&vm, pkey_call("OpenSSL.PKey.verify", 3, ver_args)));

  uint8_t bad_sig[64];
  memcpy(bad_sig, rfc8032_tv1_sig, sizeof bad_sig);
  bad_sig[0] ^= 1;
  ver_args[1] = bytes_val(bad_sig, sizeof bad_sig);
  ver_args[2] = bytes_val("", 0);
  assert(!agc_as_bool(&vm, pkey_call("OpenSSL.PKey.verify", 3, ver_args)));

  memset(bad_sig + 32, 0xff, 32);
  ver_args[1] = bytes_val(bad_sig, sizeof bad_sig);
  assert(!agc_as_bool(&vm, pkey_call("OpenSSL.PKey.verify", 3, ver_args)));

  ver_args[1] = bytes_val(rfc8032_tv1_sig, 63);
  assert(!agc_as_bool(&vm, pkey_call("OpenSSL.PKey.verify", 3, ver_args)));
  ver_args[1] = bytes_val("", 0);
  assert(!agc_as_bool(&vm, pkey_call("OpenSSL.PKey.verify", 3, ver_args)));

  agc_value short_args[2] = {alg, bytes_val(rfc8032_tv1_priv, 31)};
  assert(!agc_as_result(&vm, pkey_call("OpenSSL.PKey.new_raw_private_key", 2, short_args))->ok);
  assert(!agc_as_result(&vm, pkey_call("OpenSSL.PKey.new_raw_public_key", 2, short_args))->ok);

  agc_value bad_alg[2] = {agc_test_str("RSA"), bytes_val(rfc8032_tv1_priv, sizeof rfc8032_tv1_priv)};
  assert(!agc_as_result(&vm, pkey_call("OpenSSL.PKey.generate_key", 1, &bad_alg[0]))->ok);
  assert(!agc_as_result(&vm, pkey_call("OpenSSL.PKey.new_raw_private_key", 2, bad_alg))->ok);
  assert(!agc_as_result(&vm, pkey_call("OpenSSL.PKey.new_raw_public_key", 2, bad_alg))->ok);
}

static void test_pem_and_wrong_key_type(void) {
  agc_value alg = agc_test_str("ED25519");
  const agc_result *gen_r = agc_as_result(&vm, pkey_call("OpenSSL.PKey.generate_key", 1, &alg));
  assert(gen_r->ok);
  agc_value gen = gen_r->value;
  const agc_result *priv_pem_r = agc_as_result(&vm, pkey_call("OpenSSL.PKey.private_to_pem", 1, &gen));
  const agc_result *pub_pem_r = agc_as_result(&vm, pkey_call("OpenSSL.PKey.public_to_pem", 1, &gen));
  assert(priv_pem_r->ok && pub_pem_r->ok);
  agc_value priv_pem = priv_pem_r->value;
  agc_value pub_pem = pub_pem_r->value;

  const agc_result *priv2_r = agc_as_result(&vm, pkey_call("OpenSSL.PKey.read", 1, &priv_pem));
  const agc_result *pub2_r = agc_as_result(&vm, pkey_call("OpenSSL.PKey.read", 1, &pub_pem));
  assert(priv2_r->ok && pub2_r->ok);
  agc_value priv2 = priv2_r->value;
  agc_value pub2 = pub2_r->value;
  assert(agc_as_bool(&vm, pkey_call("OpenSSL.PKey.private?", 1, &priv2)));
  assert(!agc_as_bool(&vm, pkey_call("OpenSSL.PKey.private?", 1, &pub2)));

  agc_value msg = bytes_val("hello world", 11);
  agc_value sign_args[2] = {priv2, msg};
  agc_value sig = pkey_call("OpenSSL.PKey.sign", 2, sign_args);
  agc_value ver_args[3] = {pub2, sig, msg};
  assert(agc_as_bool(&vm, pkey_call("OpenSSL.PKey.verify", 3, ver_args)));

  /* Encrypted, empty, or malformed PEMs fail with Result error. */
  agc_value enc = agc_test_str(encrypted_pem);
  assert(!agc_as_result(&vm, pkey_call("OpenSSL.PKey.read", 1, &enc))->ok);
  agc_value empty = agc_test_str("");
  assert(!agc_as_result(&vm, pkey_call("OpenSSL.PKey.read", 1, &empty))->ok);
  agc_value bad = agc_test_str("not a pem");
  assert(!agc_as_result(&vm, pkey_call("OpenSSL.PKey.read", 1, &bad))->ok);

  /* Signing with a public-only Ed25519 key halts with RUNTIME-CRYPTO-KEY-TYPE. */
  agc_value bad_sign[2] = {pub2, msg};
  agc_test_fails_row(&vm, "OpenSSL.PKey.sign", 2, bad_sign, "RUNTIME-CRYPTO-KEY-TYPE");

  /* EC handles from PEM know they are EC and have no raw bytes; they sign and verify ECDSA P-256. */
  agc_value ec_pub_s = agc_test_str(ec_public_pem);
  agc_value ec_priv_s = agc_test_str(ec_private_pem);
  const agc_result *ec_pub_r = agc_as_result(&vm, pkey_call("OpenSSL.PKey.read", 1, &ec_pub_s));
  const agc_result *ec_priv_r = agc_as_result(&vm, pkey_call("OpenSSL.PKey.read", 1, &ec_priv_s));
  assert(ec_pub_r->ok && ec_priv_r->ok);
  agc_value ec_pub = ec_pub_r->value;
  agc_value ec_priv = ec_priv_r->value;
  assert(!agc_as_bool(&vm, pkey_call("OpenSSL.PKey.private?", 1, &ec_pub)));
  assert(agc_as_bool(&vm, pkey_call("OpenSSL.PKey.private?", 1, &ec_priv)));
  str_is(agc_as_string(&vm, pkey_call("OpenSSL.PKey.algorithm", 1, &ec_pub)), "EC");
  assert(!agc_as_result(&vm, pkey_call("OpenSSL.PKey.raw_public_key", 1, &ec_pub))->ok);
  assert(!agc_as_result(&vm, pkey_call("OpenSSL.PKey.raw_private_key", 1, &ec_priv))->ok);

  agc_value ec_ver[3] = {ec_pub, sig, msg};
  assert(!agc_as_bool(&vm, pkey_call("OpenSSL.PKey.verify", 3, ec_ver)));
  agc_value ec_sign[2] = {ec_priv, msg};
  ec_ver[1] = pkey_call("OpenSSL.PKey.sign", 2, ec_sign);
  assert(agc_as_bool(&vm, pkey_call("OpenSSL.PKey.verify", 3, ec_ver)));
  ec_sign[0] = ec_pub;
  agc_test_fails_row(&vm, "OpenSSL.PKey.sign", 2, ec_sign, "RUNTIME-CRYPTO-KEY-TYPE");

  /* An RSA handle neither signs nor verifies yet. */
  agc_value rsa_s = agc_test_str(rsa_public_pem);
  const agc_result *rsa_r = agc_as_result(&vm, pkey_call("OpenSSL.PKey.read", 1, &rsa_s));
  assert(rsa_r->ok);
  agc_value rsa_ver[3] = {rsa_r->value, sig, msg};
  agc_test_fails_row(&vm, "OpenSSL.PKey.verify", 3, rsa_ver, "RUNTIME-CRYPTO-KEY-TYPE");
}

/* A generated P-256 key signs in DER (at most 72 bytes, a fresh nonce each time); malformed signatures and a key on
   another curve are refused without a crash. */
static void test_ecdsa_p256(void) {
  agc_value alg = agc_test_str("prime256v1");
  const agc_result *gen_r = agc_as_result(&vm, pkey_call("OpenSSL.PKey.generate_key", 1, &alg));
  assert(gen_r->ok);
  agc_value key = gen_r->value;
  str_is(agc_as_string(&vm, pkey_call("OpenSSL.PKey.algorithm", 1, &key)), "EC");
  str_is(agc_text(&vm, key), "<OpenSSL.PKey EC private>");
  agc_value msg = bytes_val("ecdsa", 5);
  agc_value sign_args[2] = {key, msg};
  agc_value sig = pkey_call("OpenSSL.PKey.sign", 2, sign_args);
  const agc_bytes *sig_b = agc_as_bytes(&vm, sig);
  assert(sig_b->len >= 8 && sig_b->len <= AGC_PKEY_SIG_MAX_BYTES && sig_b->data[0] == 0x30);
  const agc_bytes *again = agc_as_bytes(&vm, pkey_call("OpenSSL.PKey.sign", 2, sign_args));
  assert(again->len != sig_b->len || memcmp(again->data, sig_b->data, sig_b->len) != 0);

  agc_value pub = pkey_call("OpenSSL.PKey.public_key", 1, &key);
  agc_value ver_args[3] = {pub, sig, msg};
  assert(agc_as_bool(&vm, pkey_call("OpenSSL.PKey.verify", 3, ver_args)));
  uint8_t bad[AGC_PKEY_SIG_MAX_BYTES + 1];
  memcpy(bad, sig_b->data, sig_b->len);
  bad[sig_b->len] = 0;
  ver_args[1] = bytes_val(bad, sig_b->len + 1);
  assert(!agc_as_bool(&vm, pkey_call("OpenSSL.PKey.verify", 3, ver_args)));
  bad[1] ^= 0x7f;
  ver_args[1] = bytes_val(bad, sig_b->len);
  assert(!agc_as_bool(&vm, pkey_call("OpenSSL.PKey.verify", 3, ver_args)));
  memset(bad, 0xff, sizeof bad);
  ver_args[1] = bytes_val(bad, sizeof bad);
  assert(!agc_as_bool(&vm, pkey_call("OpenSSL.PKey.verify", 3, ver_args)));

  agc_value p384 = agc_test_str(p384_public_pem);
  assert(!agc_as_result(&vm, pkey_call("OpenSSL.PKey.read", 1, &p384))->ok);
  agc_value ec = agc_test_str("EC");
  assert(!agc_as_result(&vm, pkey_call("OpenSSL.PKey.generate_key", 1, &ec))->ok);
}

static void test_serialization_cost(void) {
  agc_value alg = agc_test_str("Ed25519");
  agc_value small = agc_as_result(&vm, pkey_call("OpenSSL.PKey.generate_key", 1, &alg))->value;
  agc_value pem = agc_test_str(ec_private_pem);
  const agc_result *imported = agc_as_result(&vm, pkey_call("OpenSSL.PKey.read", 1, &pem));
  assert(imported->ok);
  agc_value large = imported->value;
  const char *methods[] = {"OpenSSL.PKey.public_key", "OpenSSL.PKey.public_to_pem", "OpenSSL.PKey.private_to_pem"};
  for (size_t i = 0; i < sizeof methods / sizeof *methods; i++) {
    vm.task->turn_cost = 0;
    (void)pkey_call(methods[i], 1, &small);
    int64_t small_cost = vm.task->turn_cost;
    vm.task->turn_cost = 0;
    (void)pkey_call(methods[i], 1, &large);
    assert(vm.task->turn_cost > small_cost);
  }
}

static void test_inspect(void) {
  agc_value args[2] = {agc_test_str("Ed25519"), bytes_val(rfc8032_tv1_priv, sizeof rfc8032_tv1_priv)};
  agc_value priv = agc_as_result(&vm, pkey_call("OpenSSL.PKey.new_raw_private_key", 2, args))->value;
  agc_value pub = pkey_call("OpenSSL.PKey.public_key", 1, &priv);
  str_is(agc_debug(&vm, priv), "<OpenSSL.PKey Ed25519 private>");
  str_is(agc_text(&vm, priv), "<OpenSSL.PKey Ed25519 private>");
  str_is(agc_debug(&vm, pub), "<OpenSSL.PKey Ed25519 public>");
  str_is(agc_text(&vm, pub), "<OpenSSL.PKey Ed25519 public>");
}

static void count_release(void *key) { ++*(int *)key; }

static void new_counted_key(void *count) {
#ifndef AGC_NO_GC
  assert(agc_gc_thread_enter());
#endif
  agc_pkey *key = agc_pkey_new();
  key->release = count_release;
  key->key = count;
#ifndef AGC_NO_GC
  agc_gc_thread_leave();
#endif
}

static void test_key_release(void) {
  int releases = 0;
#ifdef AGC_NO_GC
  jmp_buf limit;
  if (setjmp(limit) != 0) assert(false);
  agc_set_alloc_limit(&limit, 4096);
  new_counted_key(&releases);
  agc_release_all();
  assert(releases == 1);
  if (setjmp(limit) == 0) {
    agc_set_alloc_limit(&limit, 4096);
    new_counted_key(&releases);
    (void)agc_alloc_atomic(8192);
    assert(false);
  }
  agc_release_all();
  agc_release_all();
  assert(releases == 2);
#else
  agc_gc_allow_threads();
  uv_thread_t worker;
  assert(uv_thread_create(&worker, new_counted_key, &releases) == 0);
  assert(uv_thread_join(&worker) == 0);
  for (int i = 0; i < 2; i++) {
    agc_gc_collect();
    agc_gc_finalize_pending();
    assert(releases == 1);
  }
#endif
}

int main(void) {
  agc_init();
  agc_vm_init(&vm, NULL, stdout, stderr, INT64_MAX);
  test_rfc8032_and_raw_roundtrip();
  test_pem_and_wrong_key_type();
  test_ecdsa_p256();
  test_serialization_cost();
  test_inspect();
  test_key_release();
  return 0;
}
