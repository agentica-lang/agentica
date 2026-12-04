# Verifying an Ed25519 signature with an EC key handle fails with RUNTIME-CRYPTO-KEY-TYPE.
EC_PUBLIC = (
  "-----BEGIN PUBLIC KEY-----\n" +
  "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAE8jYY7B3cBYRjm9JF+IwdZzSlAkB2\n" +
  "n+Wp2aTddxxDUnM7mgQ6btekhuBpxfVQ+5IW/C6Kf7Jx95klnHC4+kGPIg==\n" +
  "-----END PUBLIC KEY-----\n"
)

def main() -> Void
  ec_key = OpenSSL.PKey.public_from_pem(EC_PUBLIC).unwrap!
  sig = Bytes.from_list(List.repeat(0, 64)).unwrap!
  puts(OpenSSL.PKey.ed25519_verify(ec_key, "abc".bytes, sig))
end
