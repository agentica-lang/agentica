import Types from "../syntax/types"
import Model from "builtin_model"

ROWS: List[Model.Builtin] = [
  Model.Builtin(
    name: "OpenSSL.Digest.hexdecode",
    parameters: [Model.Named(name: "text", type: Types.Type.String)],
    result: Types.Type.Result(Types.Type.Bytes),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.Digest.hexdecode.bytes",
    effects: [],
    description: (
      "Decode an even number of hex digits in either case to bytes, or an error for any other text; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.Digest.hexencode",
    parameters: [Model.Named(name: "data", type: Types.Type.Bytes)],
    result: Types.Type.String,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.Digest.hexencode.bytes",
    effects: [],
    description: "Encode bytes as two lowercase hex digits each; VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.Digest.md5",
    parameters: [Model.Named(name: "data", type: Types.Type.Bytes)],
    result: Types.Type.Bytes,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.Digest.md5.bytes",
    effects: [],
    description: (
      "Hash bytes with MD5 and return the 16 bytes of the digest; for compatibility (ETags, old " +
      "APIs), not for security; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.Digest.md5_hexdigest",
    parameters: [Model.Named(name: "data", type: Types.Type.Bytes)],
    result: Types.Type.String,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.Digest.md5_hexdigest.bytes",
    effects: [],
    description: (
      "Hash bytes with MD5 and return the digest as 32 lowercase hex digits; for compatibility " +
      "(ETags, old APIs), not for security; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.Digest.sha1",
    parameters: [Model.Named(name: "data", type: Types.Type.Bytes)],
    result: Types.Type.Bytes,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.Digest.sha1.bytes",
    effects: [],
    description: (
      "Hash bytes with SHA-1 and return the 20 bytes of the digest; for compatibility (git, old " +
      "APIs), not for security; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.Digest.sha1_hexdigest",
    parameters: [Model.Named(name: "data", type: Types.Type.Bytes)],
    result: Types.Type.String,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.Digest.sha1_hexdigest.bytes",
    effects: [],
    description: (
      "Hash bytes with SHA-1 and return the digest as 40 lowercase hex digits; for " +
      "compatibility (git, old APIs), not for security; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.Digest.sha256",
    parameters: [Model.Named(name: "data", type: Types.Type.Bytes)],
    result: Types.Type.Bytes,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.Digest.sha256.bytes",
    effects: [],
    description: "Hash bytes with SHA-256 and return the 32 bytes of the digest; VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.Digest.sha256_hexdigest",
    parameters: [Model.Named(name: "data", type: Types.Type.Bytes)],
    result: Types.Type.String,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.Digest.sha256_hexdigest.bytes",
    effects: [],
    description: "Hash bytes with SHA-256 and return the digest as 64 lowercase hex digits; VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.Digest.sha512",
    parameters: [Model.Named(name: "data", type: Types.Type.Bytes)],
    result: Types.Type.Bytes,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.Digest.sha512.bytes",
    effects: [],
    description: "Hash bytes with SHA-512 and return the 64 bytes of the digest; VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.Digest.sha512_hexdigest",
    parameters: [Model.Named(name: "data", type: Types.Type.Bytes)],
    result: Types.Type.String,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.Digest.sha512_hexdigest.bytes",
    effects: [],
    description: "Hash bytes with SHA-512 and return the digest as 128 lowercase hex digits; VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.HMAC.sha256",
    parameters: [Model.Named(name: "key", type: Types.Type.Bytes), Model.Named(name: "data", type: Types.Type.Bytes)],
    result: Types.Type.Bytes,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.HMAC.sha256.bytes",
    effects: [],
    description: (
      "HMAC-SHA256 (RFC 2104) of data (bytes) under a key of any length; returns the " +
      "32 bytes of the MAC; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.HMAC.sha256_hexdigest",
    parameters: [Model.Named(name: "key", type: Types.Type.Bytes), Model.Named(name: "data", type: Types.Type.Bytes)],
    result: Types.Type.String,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.HMAC.sha256_hexdigest.bytes",
    effects: [],
    description: (
      "HMAC-SHA256 (RFC 2104) of data (bytes) under a key of any length; returns the " +
      "MAC as 64 lowercase hex digits; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.HMAC.sha512",
    parameters: [Model.Named(name: "key", type: Types.Type.Bytes), Model.Named(name: "data", type: Types.Type.Bytes)],
    result: Types.Type.Bytes,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.HMAC.sha512.bytes",
    effects: [],
    description: (
      "HMAC-SHA512 (RFC 2104) of data (bytes) under a key of any length; returns the " +
      "64 bytes of the MAC; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.HMAC.sha512_hexdigest",
    parameters: [Model.Named(name: "key", type: Types.Type.Bytes), Model.Named(name: "data", type: Types.Type.Bytes)],
    result: Types.Type.String,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.HMAC.sha512_hexdigest.bytes",
    effects: [],
    description: (
      "HMAC-SHA512 (RFC 2104) of data (bytes) under a key of any length; returns the " +
      "MAC as 128 lowercase hex digits; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.Random.random_bytes",
    parameters: [Model.Named(name: "count", type: Types.Type.Int, default: Model.Default.Whole(16))],
    result: Types.Type.Bytes,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.Random.random_bytes.bytes",
    effects: ["random"],
    description: (
      "Draw count bytes (0..1048576, 16 by default) from the system's secure random source (OpenSSL RAND_bytes), " +
      "for keys, salts and tokens; unlike Random, never seeded; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.Random.hex",
    parameters: [Model.Named(name: "count", type: Types.Type.Int, default: Model.Default.Whole(16))],
    result: Types.Type.String,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.Random.hex",
    effects: ["random"],
    description: (
      "Draw count secure random bytes (0..1048576, 16 by default) and give them as 2 * count lowercase hex " +
      "digits; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.Random.uuid",
    parameters: [],
    result: Types.Type.String,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.Random.uuid",
    effects: ["random"],
    description: "Draw a random version 4 UUID (RFC 9562) as 36 lowercase characters; VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.HMAC.secure_compare",
    parameters: [
      Model.Named(name: "bytes", type: Types.Type.Bytes),
      Model.Named(name: "other", type: Types.Type.Bytes),
    ],
    result: Types.Type.Bool,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.HMAC.secure_compare.bytes",
    effects: [],
    description: (
      "Whether bytes and other are the same, in constant time: it compares their SHA-256 " +
      "digests with OpenSSL CRYPTO_memcmp, so the time never depends on the bytes; for checking MACs and " +
      "tokens; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.Cipher.des_ede3_cbc_encrypt",
    parameters: [
      Model.Named(name: "key", type: Types.Type.Bytes),
      Model.Named(name: "iv", type: Types.Type.Bytes),
      Model.Named(name: "data", type: Types.Type.Bytes),
    ],
    result: Types.Type.Result(Types.Type.Bytes),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.Cipher.des_ede3_cbc_encrypt",
    effects: [],
    description: (
      "Encrypt data (bytes) with Triple DES in CBC mode and no padding, for payment formats, not new designs; " +
      "a key of 16 (two-key) or 24 bytes, an 8-byte iv and data in whole 8-byte blocks, or an error; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.Cipher.des_ede3_cbc_decrypt",
    parameters: [
      Model.Named(name: "key", type: Types.Type.Bytes),
      Model.Named(name: "iv", type: Types.Type.Bytes),
      Model.Named(name: "data", type: Types.Type.Bytes),
    ],
    result: Types.Type.Result(Types.Type.Bytes),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.Cipher.des_ede3_cbc_decrypt",
    effects: [],
    description: (
      "Decrypt data (bytes) with Triple DES in CBC mode and no padding, for payment formats, not new designs; " +
      "a key of 16 (two-key) or 24 bytes, an 8-byte iv and data in whole 8-byte blocks, or an error; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.CMAC.aes",
    parameters: [Model.Named(name: "key", type: Types.Type.Bytes), Model.Named(name: "data", type: Types.Type.Bytes)],
    result: Types.Type.Result(Types.Type.Bytes),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.CMAC.aes",
    effects: [],
    description: (
      "CMAC (NIST SP 800-38B, RFC 4493) of data (bytes) with AES-128, -192 or -256 by the key size " +
      "(16, 24 or 32 bytes); the full 16-byte tag, or an error for another key size; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.CMAC.des_ede3",
    parameters: [Model.Named(name: "key", type: Types.Type.Bytes), Model.Named(name: "data", type: Types.Type.Bytes)],
    result: Types.Type.Result(Types.Type.Bytes),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.CMAC.des_ede3",
    effects: [],
    description: (
      "CMAC (NIST SP 800-38B) of data (bytes) with Triple DES, for payment formats; a key of 16 " +
      "(two-key) or 24 bytes; the full 8-byte tag, or an error for another key size; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.Cipher.aes_256_gcm_encrypt",
    parameters: [
      Model.Named(name: "key", type: Types.Type.Bytes),
      Model.Named(name: "iv", type: Types.Type.Bytes),
      Model.Named(name: "data", type: Types.Type.Bytes),
      Model.Named(name: "auth_data", type: Types.Type.Bytes, default: Model.Default.EmptyBytes),
    ],
    result: Types.Type.Result(Types.Type.Bytes),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.Cipher.aes_256_gcm_encrypt",
    effects: [],
    description: (
      "Encrypt data (bytes) with AES-256-GCM: a 32-byte key, a 12-byte iv never reused under the key and " +
      "optional auth_data, authenticated but not encrypted; the ciphertext with the 16-byte tag appended; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.Cipher.aes_256_gcm_decrypt",
    parameters: [
      Model.Named(name: "key", type: Types.Type.Bytes),
      Model.Named(name: "iv", type: Types.Type.Bytes),
      Model.Named(name: "data", type: Types.Type.Bytes),
      Model.Named(name: "auth_data", type: Types.Type.Bytes, default: Model.Default.EmptyBytes),
    ],
    result: Types.Type.Result(Types.Type.Bytes),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.Cipher.aes_256_gcm_decrypt",
    effects: [],
    description: (
      "Decrypt AES-256-GCM data (the ciphertext with its 16-byte tag appended) under the same key, iv and " +
      "auth_data; a tag that does not match is an error, never partial plaintext; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.KDF.pbkdf2_hmac_sha256",
    parameters: [
      Model.Named(name: "password", type: Types.Type.Bytes),
      Model.Named(name: "salt", type: Types.Type.Bytes),
      Model.Named(name: "iterations", type: Types.Type.Int),
      Model.Named(name: "length", type: Types.Type.Int),
    ],
    result: Types.Type.Result(Types.Type.Bytes),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.KDF.pbkdf2_hmac_sha256",
    effects: [],
    description: (
      "Derive length bytes (1 to 1048576) from a password and a salt with PBKDF2-HMAC-SHA256 (RFC 8018) and at " +
      "least 1 iteration, iterations * ceil(length / 32) at most 50000000; a password or salt over 1048576 " +
      "bytes is an error; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.KDF.scrypt",
    parameters: [
      Model.Named(name: "password", type: Types.Type.Bytes),
      Model.Named(name: "salt", type: Types.Type.Bytes),
      Model.Named(name: "n", type: Types.Type.Int),
      Model.Named(name: "r", type: Types.Type.Int),
      Model.Named(name: "p", type: Types.Type.Int),
      Model.Named(name: "length", type: Types.Type.Int),
    ],
    result: Types.Type.Result(Types.Type.Bytes),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.KDF.scrypt",
    effects: [],
    description: (
      "Derive length bytes (1 to 1048576) from a password and a salt with scrypt (RFC 7914): cost n, a power " +
      "of 2, block size r and parallelization p, in at most 1025 MiB (128 * r * (n + p + 2) bytes) and with " +
      "r * p * (n + 16) at most 2^25, or an error; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.RSA.public_encrypt_oaep",
    parameters: [Model.Named(name: "pem", type: Types.Type.String), Model.Named(name: "data", type: Types.Type.Bytes)],
    result: Types.Type.Result(Types.Type.Bytes),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.RSA.public_encrypt_oaep",
    effects: ["random"],
    description: (
      "Encrypt data (bytes) with the RSA public key in pem (PUBLIC KEY or RSA PUBLIC KEY) and OAEP padding with " +
      "SHA-1; at most the key size less 42 bytes; a bad PEM, a key that is not RSA or data too long is an error; " +
      "VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.generate_key",
    parameters: [
      Model.Named(name: "algorithm", type: Types.Type.String),
      Model.Named(name: "bits", type: Types.Type.Int, default: Model.Default.Whole(2048)),
    ],
    result: Types.Type.Result(Types.Type.Opaque("OpenSSL.PKey")),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.generate_key",
    effects: ["random"],
    description: (
      "Generate a fresh keypair handle: \"Ed25519\", \"X25519\", \"prime256v1\" for an EC key on P-256, or " +
      "\"RSA\" of bits (2048 to 16384); VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.new_raw_private_key",
    parameters: [
      Model.Named(name: "algorithm", type: Types.Type.String),
      Model.Named(name: "key", type: Types.Type.Bytes),
    ],
    result: Types.Type.Result(Types.Type.Opaque("OpenSSL.PKey")),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.new_raw_private_key",
    effects: [],
    description: (
      "Import raw private key bytes for algorithm (32 bytes for \"Ed25519\" or \"X25519\") " +
      "into an OpenSSL.PKey handle; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.new_raw_public_key",
    parameters: [
      Model.Named(name: "algorithm", type: Types.Type.String),
      Model.Named(name: "key", type: Types.Type.Bytes),
    ],
    result: Types.Type.Result(Types.Type.Opaque("OpenSSL.PKey")),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.new_raw_public_key",
    effects: [],
    description: (
      "Import raw public key bytes for algorithm (32 bytes for \"Ed25519\" or \"X25519\") " +
      "into a public-only handle; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.read",
    parameters: [Model.Named(name: "pem", type: Types.Type.String)],
    result: Types.Type.Result(Types.Type.Opaque("OpenSSL.PKey")),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.read",
    effects: [],
    description: (
      "Import a PEM public key (SPKI) or unencrypted private key (PKCS#8) into an OpenSSL.PKey handle; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.public_key",
    parameters: [Model.Named(name: "key", type: Types.Type.Opaque("OpenSSL.PKey"))],
    result: Types.Type.Opaque("OpenSSL.PKey"),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.public_key",
    effects: [],
    description: "Extract a public-only OpenSSL.PKey handle without private key material; VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.raw_private_key",
    parameters: [Model.Named(name: "key", type: Types.Type.Opaque("OpenSSL.PKey"))],
    result: Types.Type.Result(Types.Type.Bytes),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.raw_private_key",
    effects: [],
    description: "Export the raw private key bytes of an OpenSSL.PKey handle (32 for Ed25519 and X25519); VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.raw_public_key",
    parameters: [Model.Named(name: "key", type: Types.Type.Opaque("OpenSSL.PKey"))],
    result: Types.Type.Result(Types.Type.Bytes),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.raw_public_key",
    effects: [],
    description: "Export the raw public key bytes of an OpenSSL.PKey handle (32 for Ed25519 and X25519); VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.private_to_pem",
    parameters: [Model.Named(name: "key", type: Types.Type.Opaque("OpenSSL.PKey"))],
    result: Types.Type.Result(Types.Type.String),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.private_to_pem",
    effects: [],
    description: "Export the private key of an OpenSSL.PKey handle as unencrypted PKCS#8 PEM; VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.public_to_pem",
    parameters: [Model.Named(name: "key", type: Types.Type.Opaque("OpenSSL.PKey"))],
    result: Types.Type.Result(Types.Type.String),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.public_to_pem",
    effects: [],
    description: "Export the public key of an OpenSSL.PKey handle as SubjectPublicKeyInfo PEM; VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.algorithm",
    parameters: [Model.Named(name: "key", type: Types.Type.Opaque("OpenSSL.PKey"))],
    result: Types.Type.String,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.algorithm",
    effects: [],
    description: "Return the key algorithm name of an OpenSSL.PKey handle (such as \"Ed25519\"); VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.private?",
    parameters: [Model.Named(name: "key", type: Types.Type.Opaque("OpenSSL.PKey"))],
    result: Types.Type.Bool,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.private?",
    effects: [],
    description: "True when the OpenSSL.PKey handle holds a private key; VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.sign",
    parameters: [
      Model.Named(name: "key", type: Types.Type.Opaque("OpenSSL.PKey")),
      Model.Named(name: "data", type: Types.Type.Bytes),
      Model.Named(name: "digest", type: Types.Type.String, default: Model.Default.Text("SHA256")),
    ],
    result: Types.Type.Bytes,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.sign",
    effects: ["random"],
    description: (
      "Sign data with a private key: Ed25519 (64 bytes), ECDSA P-256 with SHA-256 (DER), or RSA PKCS#1 v1.5 " +
      "with digest SHA256, SHA384 or SHA512; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.sign_pss",
    parameters: [
      Model.Named(name: "key", type: Types.Type.Opaque("OpenSSL.PKey")),
      Model.Named(name: "data", type: Types.Type.Bytes),
      Model.Named(name: "digest", type: Types.Type.String, default: Model.Default.Text("SHA256")),
    ],
    result: Types.Type.Bytes,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.sign_pss",
    effects: ["random"],
    description: (
      "Sign data with an RSA private key in RSASSA-PSS: digest SHA256, SHA384 or SHA512, MGF1 on the same digest " +
      "and a salt as long as the digest; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.verify",
    parameters: [
      Model.Named(name: "key", type: Types.Type.Opaque("OpenSSL.PKey")),
      Model.Named(name: "signature", type: Types.Type.Bytes),
      Model.Named(name: "data", type: Types.Type.Bytes),
      Model.Named(name: "digest", type: Types.Type.String, default: Model.Default.Text("SHA256")),
    ],
    result: Types.Type.Bool,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.verify",
    effects: [],
    description: (
      "Verify a signature of key.sign over data: Ed25519, ECDSA P-256 (SHA-256, DER) or RSA PKCS#1 v1.5 with " +
      "digest; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.verify_pss",
    parameters: [
      Model.Named(name: "key", type: Types.Type.Opaque("OpenSSL.PKey")),
      Model.Named(name: "signature", type: Types.Type.Bytes),
      Model.Named(name: "data", type: Types.Type.Bytes),
      Model.Named(name: "digest", type: Types.Type.String, default: Model.Default.Text("SHA256")),
    ],
    result: Types.Type.Bool,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.verify_pss",
    effects: [],
    description: "Verify an RSASSA-PSS signature of key.sign_pss over data, digest and a salt as long as it; VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.derive",
    parameters: [
      Model.Named(name: "key", type: Types.Type.Opaque("OpenSSL.PKey")),
      Model.Named(name: "peer_key", type: Types.Type.Opaque("OpenSSL.PKey")),
    ],
    result: Types.Type.Result(Types.Type.Bytes),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.derive",
    effects: [],
    description: (
      "The 32-byte shared secret of an X25519 or EC P-256 private key and the public key of a peer of the same " +
      "type; a low-order X25519 peer is an error; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.from_jwk",
    parameters: [Model.Named(name: "jwk", type: Types.Type.Json)],
    result: Types.Type.Result(Types.Type.Opaque("OpenSSL.PKey")),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.from_jwk",
    effects: [],
    description: (
      "Import a JWK (a JSON object) of an Ed25519, X25519, EC P-256 or RSA key, private when it has \"d\"; a " +
      "kty, crv or alg that does not fit the key is an error; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.public_to_jwk",
    parameters: [Model.Named(name: "key", type: Types.Type.Opaque("OpenSSL.PKey"))],
    result: Types.Type.Result(Types.Type.Json),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.public_to_jwk",
    effects: [],
    description: "Export the public key of an OpenSSL.PKey handle as a JWK (RFC 7517), a JSON object; VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.private_to_jwk",
    parameters: [Model.Named(name: "key", type: Types.Type.Opaque("OpenSSL.PKey"))],
    result: Types.Type.Result(Types.Type.Json),
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.private_to_jwk",
    effects: [],
    description: "Export the private key of an OpenSSL.PKey handle as a JWK, a JSON object with \"d\"; VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.sign_jws",
    parameters: [
      Model.Named(name: "key", type: Types.Type.Opaque("OpenSSL.PKey")),
      Model.Named(name: "data", type: Types.Type.Bytes),
    ],
    result: Types.Type.Bytes,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.sign_jws",
    effects: ["random"],
    description: "Sign data with an EC P-256 private key: ECDSA SHA-256 as the 64-byte r||s of JWS ES256; VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "OpenSSL.PKey.verify_jws",
    parameters: [
      Model.Named(name: "key", type: Types.Type.Opaque("OpenSSL.PKey")),
      Model.Named(name: "signature", type: Types.Type.Bytes),
      Model.Named(name: "data", type: Types.Type.Bytes),
    ],
    result: Types.Type.Bool,
    rule: Model.Rule.Plain,
    implementation: "OpenSSL.PKey.verify_jws",
    effects: [],
    description: "Verify a 64-byte raw r||s ES256 signature of key.sign_jws over data with an EC P-256 key; VM only.",
    alternatives: [],
  ),
]
