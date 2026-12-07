# ECDSA P-256 with SHA-256 on OpenSSL: the RFC 6979 §A.2.5 signatures in DER
# verify with the key of that appendix, a generated key signs and verifies
# through a PEM round trip, tampered and malformed signatures are false, and a
# key on another curve or that fails OpenSSL's check is a crypto.key error.
RFC6979_PRIVATE = (
  "-----BEGIN PRIVATE KEY-----\n" +
  "MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgya+p2EW6dRZrXCFX\n" +
  "Z7HWk05Qw9s26JsSe4piKxIPZyGhRANCAARg/tS6JVqdMclh63TGNW1owEm4kjth\n" +
  "+mzmaWIuYPKftnkD/hAIuLyZpBrp6VYovGTy8bIMLX6fUXejwpTURiKZ\n" +
  "-----END PRIVATE KEY-----\n"
)
RFC6979_PUBLIC = (
  "-----BEGIN PUBLIC KEY-----\n" +
  "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEYP7UuiVanTHJYet0xjVtaMBJuJI7\n" +
  "Yfps5mliLmDyn7Z5A/4QCLi8maQa6elWKLxk8vGyDC1+n1F3o8KU1EYimQ==\n" +
  "-----END PUBLIC KEY-----\n"
)
# The RFC 6979 key with its last point byte changed: not on the curve.
OFF_CURVE_PUBLIC = (
  "-----BEGIN PUBLIC KEY-----\n" +
  "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEYP7UuiVanTHJYet0xjVtaMBJuJI7\n" +
  "Yfps5mliLmDyn7Z5A/4QCLi8maQa6elWKLxk8vGyDC1+n1F3o8KU1EYimA==\n" +
  "-----END PUBLIC KEY-----\n"
)
# The RFC 6979 private scalar with the public point of another key.
MISMATCHED_PRIVATE = (
  "-----BEGIN PRIVATE KEY-----\n" +
  "MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgya+p2EW6dRZrXCFX\n" +
  "Z7HWk05Qw9s26JsSe4piKxIPZyGhRANCAATyNhjsHdwFhGOb0kX4jB1nNKUCQHaf\n" +
  "5anZpN13HENSczuaBDpu16SG4GnF9VD7khb8Lop/snH3mSWccLj6QY8i\n" +
  "-----END PRIVATE KEY-----\n"
)
P384_PUBLIC = (
  "-----BEGIN PUBLIC KEY-----\n" +
  "MHYwEAYHKoZIzj0CAQYFK4EEACIDYgAEHaWEBxIuE5HdeYDbPT/w3egG/8x0Ua+h\n" +
  "8st+ipLaOnuzqLJCkKPWyoUJv2FT81Jzft5F2EqEjDHWHfvpzURmhYg2ry/QjZoE\n" +
  "QxZAQzWxq+Gm6rnDft+NDqgGGNzxmCWU\n" +
  "-----END PUBLIC KEY-----\n"
)
SIG_SAMPLE = (
  "3046022100efd48b2aacb6a8fd1140dd9cd45e81d69d2c877b56aaf991c34d0ea84eaf3716" +
  "022100f7cb1c942d657c41d436c7a1b6e29f65f3e900dbb9aff4064dc4ab2f843acda8"
)
SIG_TEST = (
  "3045022100f1abb023518351cd71d881567b1ea663ed3efcf6c5132b354f28d3b0b7d38367" +
  "0220019f4113742a2b14bd25926b49c649155f267e60d3814b4c0cc84250e46f0083"
)

def hex(text: String) -> Bytes = OpenSSL.Digest.hexdecode(text).unwrap!

def flip(data: Bytes, index: Int) -> Bytes
  data.take(index) + Bytes.from_list([Int.bit_xor(data[index], 1)]).unwrap! + data.drop(index + 1)
end

def show[T](label: String, r: Result[T]) -> Void
  case r
    ok(_) -> puts("#{label} ok")
    error(e) -> puts("#{label} error kind=#{e.kind}")
  end
end

def main() -> Void
  pub = OpenSSL.PKey.read(RFC6979_PUBLIC).unwrap!
  priv = OpenSSL.PKey.read(RFC6979_PRIVATE).unwrap!
  _ = IO.inspect(priv)
  _ = IO.inspect(pub)
  puts("rfc6979 sample #{pub.verify(hex(SIG_SAMPLE), "sample".bytes)} test #{pub.verify(hex(SIG_TEST), "test".bytes)}")
  puts("swapped #{pub.verify(hex(SIG_SAMPLE), "test".bytes)}")
  puts("derived pem #{priv.public_key.public_to_pem.unwrap! == RFC6979_PUBLIC}")

  # ECDSA draws a fresh nonce: two signatures of the same data differ and both verify.
  msg = "hello agentica".bytes
  a = priv.sign(msg)
  b = priv.sign(msg)
  puts("fresh #{a != b} #{pub.verify(a, msg)} #{pub.verify(b, msg)} #{priv.verify(a, msg)}")
  puts("der #{a[0] == 0x30} #{a.size >= 8 and a.size <= 72}")

  gen = OpenSSL.PKey.generate_key("prime256v1").unwrap!
  _ = IO.inspect(gen)
  gen_pub = OpenSSL.PKey.read(gen.public_to_pem.unwrap!).unwrap!
  gen_priv = OpenSSL.PKey.read(gen.private_to_pem.unwrap!).unwrap!
  sig = gen_priv.sign(msg)
  puts("generated #{gen.algorithm} #{gen_pub.verify(sig, msg)} #{gen_pub.private?} #{gen_priv.private?}")
  nist = OpenSSL.PKey.generate_key("P-256").unwrap!
  puts("P-256 #{nist.algorithm} #{nist.verify(nist.sign(msg), msg)}")
  puts("empty data #{gen.verify(gen.sign("".bytes), "".bytes)}")

  puts("other key #{pub.verify(sig, msg)}")
  puts("bad msg #{gen_pub.verify(sig, "hello!".bytes)}")
  puts("bad r #{gen_pub.verify(flip(sig, 6), msg)}")
  puts("bad der #{gen_pub.verify(flip(sig, 0), msg)}")
  puts("trailing #{gen_pub.verify(sig + hex("00"), msg)}")
  puts("short #{gen_pub.verify(sig.take(sig.size - 1), msg)}")
  puts("empty #{gen_pub.verify("".bytes, msg)}")
  puts("raw r||s #{gen_pub.verify(Bytes.from_list(List.repeat(1, 64)).unwrap!, msg)}")
  puts("too long #{gen_pub.verify(Bytes.from_list(List.repeat(0, 73)).unwrap!, msg)}")

  show("generate EC", OpenSSL.PKey.generate_key("EC"))
  show("generate P-384", OpenSSL.PKey.generate_key("secp384r1"))
  show("raw EC", OpenSSL.PKey.new_raw_public_key("prime256v1", hex("04" + "00" * 64)))
  show("raw pub", gen.raw_public_key)
  show("P-384 pem", OpenSSL.PKey.read(P384_PUBLIC))
  show("off curve", OpenSSL.PKey.read(OFF_CURVE_PUBLIC))
  show("mismatched", OpenSSL.PKey.read(MISMATCHED_PRIVATE))
end
