# RSA signatures on OpenSSL: the RS256 example of RFC 7515 §A.2 signs to its
# signature bytes (PKCS#1 v1.5 is deterministic), the PS384 example of RFC 7520
# §4.2 verifies (PSS is randomized, so it is verified, never compared), a
# generated key signs and verifies RS256/384/512 and PS256/384/512 through a PEM
# round trip, tampered data, another digest or the other padding are false, and
# keys under 2048 or over 16384 bits are a crypto.key error.
RFC7515_PRIVATE = (
  "-----BEGIN PRIVATE KEY-----\n" +
  "MIIEvQIBADANBgkqhkiG9w0BAQEFAASCBKcwggSjAgEAAoIBAQCh+BYK4uPJtGXO\n" +
  "jS1lYmM2K5J9vinh8CR3/BYlzJChNuOL2TSXxbbqY913EeZ8dCn5VrD7io8ImtxL\n" +
  "aYk8wTM/U+3QGbh3hCUv7JFP5IV3aVlL6kKA0ywPVb9ilE8TA5a8bpvfbr3SvaNn\n" +
  "juygxmj3AbONv/s4yDQs4v5tJ/reSlpIdJed1LnPmt7Ex1sFhSwsD174pcF1A5L5\n" +
  "ROjtZMEQxrZHYJqkeDrrnGya11UxMFBji4NmXG9veoKjlnAqH2QbgtPr8jkiGUkf\n" +
  "toaHLFcW9Qr4NY2ai50Xw0Byj3+H2JoY2PyrZ62EWQwuz3WTOTY8BwNNb2BvniHg\n" +
  "VFbK5emhAgMBAAECggEAEq5xpGnNCivDflJsRQBXHx1hdR1k6Ulwe2JZD50LpXyW\n" +
  "PEAeP88vLNO97IjlA7/GQ5sLKMgvfTeXZx9SE+7YwVol2NXOoAJe46sui395IW/G\n" +
  "O+pWJ1O0BkTGoVEn2bKVRUCgu+GjBVaYLU6f3l9kJfFNS3E0QbVdxzubSu3Mkqzj\n" +
  "kn439X0M/V51gfpRLI9JYanrC4D4qAdGcopV/0ZHHzQlBjudU2QvXt4ehNYTCBr6\n" +
  "XCLQUShb1juUO1ZdiYoFaFQT5Tw8bGUl/x/jTj3ccPDVZFD9pIuhLhBOneufuBiB\n" +
  "4cS98l2SR/RQyGWSeWjnczT0QU91p1DhOVRuOopznQKBgQDgHMQQ60imZV1URk0K\n" +
  "pLttoLhyt3SmqdEf/kgHePDdtzEafpAu+cS191R2JiuoF2yzWXnwFDcqGigp5BNr\n" +
  "0AHQfD8/Lk8l1Mk09jxxCfui5nYooNyac8YFjm3vItzVCVDnEd3BbVWG8qf6deqE\n" +
  "lMGAg+C2V0L4oNXnP7LZcPAZRwKBgQC5A8R+CZW2MvRTLLHzwZkUXV866cff7tx6\n" +
  "kqa0finGG0KgeqlaZPxgCZnFp7AeAcCMtiynVlJ7vMVgePsLq6XtON4tB5kP9jAP\n" +
  "rq3rbAOal78eUH5OcED6eNuCV8ixEu1eWcPNCS/l1OW1EnXUEoEHKl54Xrrz2uNw\n" +
  "kgMTP1FZ1wKBgAcCn1dwJKufzBWQxWQp1vsM5fggqPN1qGb5y0MAk3g7/Ls5bkUp\n" +
  "5u9SN0Ai3Ya6hNnvWJMb7sXQX6U/zyO2M/hTip7tUeh7CXgwo59dkpN75gJLVds2\n" +
  "9+DAncu3KXU4f2Fa+7bLNrur53k8KwPOq2bbuTG69QtV7Jr5MR0AHWKNAoGBAIf/\n" +
  "evpitUf+4JYbLpvNXWcY052Mpz22aR84mY3nh3F2LF2mjMJDpTg7FmuyPcVw6EcG\n" +
  "yoAe9fa65iNqCq+jdw6PVNGo2hxfjSiZ8IIzHdsPXI89//pMjZcQK9r+CCoRjaZj\n" +
  "OYiIDktVWZzmevJuv6WywUqd57LE3Zar3dLSIkx1AoGAIYd7DHOhrWvxkwPQsRM2\n" +
  "tOgrjbcrfvtQJipd+DlcxyVuuM9sQLdgjVk2oy26F0EmpScGLq2MowX7fhd/QJQ3\n" +
  "ydy5cY7YIBi87w93IKLEdfnbJtoOPLUW0ITrJReOgo1cq9SbsxYawBgfp/gh6A56\n" +
  "03k2+ZQwVK0JKSHuLFkuQ3U=\n" +
  "-----END PRIVATE KEY-----\n"
)
RFC7520_PUBLIC = (
  "-----BEGIN PUBLIC KEY-----\n" +
  "MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAn4EPtAOCc9AlkeQHPzHS\n" +
  "tgAbgs7bTZLwUBZdR8/KuKPEHLd4rHVTeT+O+XV2jRojdNhxJWTDvNd7nqQ0VEiZ\n" +
  "QHz/AJmSCpMaJMRBSFKrKb2wqVwGU/NsYOYL+QtiWN2lbzcEe6XC0dApr5ydQLrH\n" +
  "qkHHig3RBordaZ6Aj+oBHqFEHYpPe7Tpe+OfVfHd1E6cS6M1FZcD1NNLYD5lFHpP\n" +
  "I9bTwJlsde3uhGqC0ZCuEHg8lhzwOHrtIQbS0FVbb9k3+tVTU4fg/3L/vniUFAKw\n" +
  "uCLqKnS2BYwdq/mzSnbLY7h/qixoR7jig3//kRhuaxwUkRz5iaiQkqgc5gHdrNP5\n" +
  "zwIDAQAB\n" +
  "-----END PUBLIC KEY-----\n"
)
RSA_PSS_PUBLIC = (
  "-----BEGIN PUBLIC KEY-----\n" +
  "MIIBIDALBgkqhkiG9w0BAQoDggEPADCCAQoCggEBAOYVoH/DRv4qSF9V5SW3dNaD\n" +
  "/bhAW0JGCDUCs9Waa0F8+F6S2MZGVZyXtzf8oTZD5ith6ix8BMeMYlShFBJFS691\n" +
  "jPrvlA2wggGjE/c8kKPB6LfQFNDjSvdEfScxM7tJFpxu+79+iPkNn3+FxfDoeDG5\n" +
  "1khX1o1H4CPU94w1tztWZ4NbNBhXh23kczeNdC8IjIPD9eeq+ckJ8Y5KzZ1/q/uW\n" +
  "+WVG2mLb7JX/3Et6Xn1Ew5/2pwHACbDedC4X6Qxso8JYkhwubTBmFpdjBORWvM+n\n" +
  "iJKp9cyRHcYBl4jZZEWN6/06e0sa4Uui8F7ifX20VqlP5HEdLMu69YabzbumMkcC\n" +
  "AwEAAQ==\n" +
  "-----END PUBLIC KEY-----\n"
)
RS256_SIG = (
  "702e218943e88fd11eb5d82dbf7845f34106ae1b81fff7731116add1717d83656d420afd" +
  "3c96eedd73a2663e5166687b000b87226e0187ed1073f945e582adfcef16d85a798ee8c6" +
  "6ddb3db8975b17d09402beedd5d9d97007108db28160d5f8040ca7445762b81fbe7ff9d9" +
  "2e0ae76f24f25b33bbe6f44ae61eb1040acb20044d3ef9128ed40130795bd4bd3b41eeca" +
  "d066ab651981fde48df77f372dc38b9fafdd3befb18b5da3cc3c2eb02f9e3a41d612caad" +
  "15911273a05f23b9e838faaf849d698429ef5a1e88798236c3d40e604522a544c8f27a7a" +
  "2db80663d16cf7caea56de405cb2215a45b2c25566b55ac1a748a070dfc8a32a469543d0" +
  "19eefb47"
)
PS384_SIG = (
  "72edb6781aa46032a02254e9cc35c6bda15fcfa586a33edf50371f4f49243b2e369a2021" +
  "daac81ce4d7112c9e4d88a4debeb4f89de95ae494792ab06a83a8709d3fa3bc4d3079743" +
  "0c8b65955a3aff538b3e971b52b8625123316db5d4bddbd65f383e503f1b8a245e40595f" +
  "cf6f3319656c76234051ff199f23c4815167e38d9974daa254946606aad84577bc3ff8a3" +
  "43ba7c55dcf44d3af151e4f7966f1df6c867af695f253f089948ef000d977b3d8c969f1c" +
  "044e5ac03cd3d2a2349faba23f568237fdbf8cb01e41396a447b5f6bae10412526140023" +
  "54a3db0728bbc61a34b9339c6c7e75d1ae8662625401f9968f067aa03e227caa3c0d833e" +
  "5fbd846b"
)
RS256_INPUT = (
  "eyJhbGciOiJSUzI1NiJ9.eyJpc3MiOiJqb2UiLA0KICJleHAiOjEzMDA4MTkzODAsDQogImh0dHA6Ly9leGFtcGxlLmNvbS9pc19" +
  "yb290Ijp0cnVlfQ"
)
PS384_INPUT = (
  "eyJhbGciOiJQUzM4NCIsImtpZCI6ImJpbGJvLmJhZ2dpbnNAaG9iYml0b24uZXhhbXBsZSJ9.SXTigJlzIGEgZGFuZ2Vyb3VzIGJ" +
  "1c2luZXNzLCBGcm9kbywgZ29pbmcgb3V0IHlvdXIgZG9vci4gWW91IHN0ZXAgb250byB0aGUgcm9hZCwgYW5kIGlmIHlvdSBkb24" +
  "ndCBrZWVwIHlvdXIgZmVldCwgdGhlcmXigJlzIG5vIGtub3dpbmcgd2hlcmUgeW91IG1pZ2h0IGJlIHN3ZXB0IG9mZiB0by4"
)

def hex(text: String) -> Bytes = OpenSSL.Digest.hexdecode(text).unwrap!

def flip(data: Bytes, index: Int) -> Bytes
  data.take(index) + Bytes.from_list([Int.bit_xor(data[index], 1)]).unwrap! + data.drop(index + 1)
end

# A SubjectPublicKeyInfo PEM of an RSA key whose DER is der_hex, 60 Base64 characters a line.
def public_pem(der_hex: String) -> String
  "-----BEGIN PUBLIC KEY-----\n" + Base64.encode64(hex(der_hex)) + "-----END PUBLIC KEY-----\n"
end

def show[T](label: String, r: Result[T]) -> Void
  case r
    ok(_) -> puts("#{label} ok")
    error(e) -> puts("#{label} error kind=#{e.kind}")
  end
end

def main() -> Void
  rfc7515 = OpenSSL.PKey.read(RFC7515_PRIVATE).unwrap!
  _ = IO.inspect(rfc7515)
  input = RS256_INPUT.bytes
  sig = rfc7515.sign(input)
  puts("rfc7515 RS256 #{OpenSSL.Digest.hexencode(sig) == RS256_SIG} #{rfc7515.public_key.verify(hex(RS256_SIG), input)}")
  puts("rfc7515 tampered #{rfc7515.verify(sig, flip(input, 0))} #{rfc7515.verify(flip(sig, 100), input)}")
  puts("rfc7515 RS384 #{rfc7515.verify(sig, input, digest: "SHA384")}")

  rfc7520 = OpenSSL.PKey.read(RFC7520_PUBLIC).unwrap!
  ps384 = hex(PS384_SIG)
  payload = PS384_INPUT.bytes
  puts("rfc7520 PS384 #{rfc7520.verify_pss(ps384, payload, digest: "SHA384")}")
  puts("rfc7520 PS256 #{rfc7520.verify_pss(ps384, payload)} RS384 #{rfc7520.verify(ps384, payload, digest: "SHA384")}")
  puts("rfc7520 tampered #{rfc7520.verify_pss(ps384, flip(payload, 10), digest: "SHA384")}")

  gen = OpenSSL.PKey.generate_key("RSA").unwrap!
  _ = IO.inspect(gen)
  priv = OpenSSL.PKey.read(gen.private_to_pem.unwrap!).unwrap!
  pub = OpenSSL.PKey.read(gen.public_to_pem.unwrap!).unwrap!
  _ = IO.inspect(pub)
  puts("pem #{priv.algorithm} #{priv.private?} #{pub.private?} #{priv.public_key.public_to_pem.unwrap! == gen.public_to_pem.unwrap!}")
  msg = "hello agentica".bytes
  for digest in ["SHA256", "SHA384", "SHA512"]
    rs = priv.sign(msg, digest: digest)
    ps = priv.sign_pss(msg, digest: digest)
    again = priv.sign_pss(msg, digest: digest)
    puts("RS #{digest} #{rs.size} #{pub.verify(rs, msg, digest: digest)} #{rs == priv.sign(msg, digest: digest)}")
    puts("PS #{digest} #{ps.size} #{pub.verify_pss(ps, msg, digest: digest)} #{ps != again} #{pub.verify_pss(again, msg, digest: digest)}")
    puts("tampered #{digest} #{pub.verify(rs, flip(msg, 3), digest: digest)} #{pub.verify_pss(flip(ps, 0), msg, digest: digest)}")
    puts("other padding #{digest} #{pub.verify(ps, msg, digest: digest)} #{pub.verify_pss(rs, msg, digest: digest)}")
  end
  rs256 = priv.sign(msg)
  puts("wrong digest #{pub.verify(rs256, msg, digest: "SHA512")} #{pub.verify_pss(priv.sign_pss(msg), msg, digest: "SHA384")}")
  puts("other key #{rfc7515.verify(rs256, msg)}")
  puts("empty data #{pub.verify(priv.sign("".bytes), "".bytes)} #{pub.verify_pss(priv.sign_pss("".bytes), "".bytes)}")
  puts("short sig #{pub.verify(rs256.take(255), msg)} empty #{pub.verify("".bytes, msg)} long #{pub.verify(rs256 + hex("00"), msg)}")
  ones = hex("ff" * 256)
  puts("all 0xff #{pub.verify(ones, msg)} #{pub.verify_pss(ones, msg)}")
  big = OpenSSL.PKey.generate_key("RSA", bits: 3072).unwrap!
  puts("3072 #{big.sign(msg).size} #{big.verify(big.sign(msg, digest: "SHA512"), msg, digest: "SHA512")}")

  ec = OpenSSL.PKey.generate_key("prime256v1").unwrap!
  ed = OpenSSL.PKey.generate_key("Ed25519").unwrap!
  puts("own digest #{ec.verify(ec.sign(msg, digest: "SHA256"), msg, digest: "sha256")} #{ed.verify(ed.sign(msg), msg)}")

  show("generate 1024", OpenSSL.PKey.generate_key("RSA", bits: 1024))
  show("generate 2047", OpenSSL.PKey.generate_key("RSA", bits: 2047))
  show("generate 16385", OpenSSL.PKey.generate_key("RSA", bits: 16385))
  show("generate Ed25519 bits", OpenSSL.PKey.generate_key("Ed25519", bits: 4096))
  # Moduli of all 0xff bytes: 1024 bits, and 16392 bits, past OpenSSL's 16384.
  short = "30819f300d06092a864886f70d010101050003818d00308189028181" + "00" + "ff" * 128 + "0203010001"
  long = "30820823300d06092a864886f70d01010105000382081000" + "3082080b02820802" + "00" + "ff" * 2049 + "0203010001"
  show("read 1024", OpenSSL.PKey.read(public_pem(short)))
  show("read 16392", OpenSSL.PKey.read(public_pem(long)))
  show("read RSA-PSS", OpenSSL.PKey.read(RSA_PSS_PUBLIC))
end
