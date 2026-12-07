# Verifying an RSA-PSS signature with an Ed25519 key handle fails with RUNTIME-CRYPTO-KEY-TYPE.
def main() -> Void
  key = OpenSSL.PKey.generate_key("Ed25519").unwrap!.public_key
  sig = Bytes.from_list(List.repeat(0, 64)).unwrap!
  puts(key.verify_pss(sig, "abc".bytes))
end
