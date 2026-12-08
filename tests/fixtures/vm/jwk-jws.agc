# JWK import and export (RFC 7517, RFC 7518 §6, RFC 8037) and ES256 in the raw r||s form of JWS (RFC 7515 §A.3, RFC
# 7518 §3.4) on OpenSSL.PKey: the RFC example keys import and sign or verify to the RFC's answers, export gives the
# same members back, the DER and raw forms do not verify as each other, and a JWK whose kty, crv, alg or numbers do
# not fit its key is a crypto.key error.
# RFC 7515 §A.3: the ES256 key, members in the order export writes them.
ES256_JWK = (
  "{\"kty\":\"EC\",\"crv\":\"P-256\",\"x\":\"f83OJ3D2xF1Bg8vub9tLe1gHMzV76e8Tus9uPHvRVEU\",\"y\":\"x_FE" +
  "zRu9m36HLN_tue659LNpXW6pCyStikYjKIWI5a0\",\"d\":\"jpsQnnGQmL-YBIffH1136cspYG6-0iY7X1fCE9-E9LI\"}"
)

ES256_INPUT = (
  "eyJhbGciOiJFUzI1NiJ9.eyJpc3MiOiJqb2UiLA0KICJleHAiOjEzMDA4MTkzODAsDQogImh0dHA6Ly9leGFtcGxlLmNvbS9pc19" +
  "yb290Ijp0cnVlfQ"
)

ES256_SIG = "DtEhU3ljbEg8L38VWAfUAqOyKAM6-Xx-F4GawxaepmXFCgfTjDxw5djxLa8ISlSApmWQxfKTUJqPP3-Kg6NU1Q"

# RFC 7515 §A.2: the RS256 key; PKCS#1 v1.5 is deterministic, so the signature is the RFC's to the byte.
RS256_JWK = (
  "{\"kty\":\"RSA\",\"n\":\"ofgWCuLjybRlzo0tZWJjNiuSfb4p4fAkd_wWJcyQoTbji9k0l8W26mPddxHmfHQp-Vaw-4qPCJr" +
  "cS2mJPMEzP1Pt0Bm4d4QlL-yRT-SFd2lZS-pCgNMsD1W_YpRPEwOWvG6b32690r2jZ47soMZo9wGzjb_7OMg0LOL-bSf63kpaSHS" +
  "XndS5z5rexMdbBYUsLA9e-KXBdQOS-UTo7WTBEMa2R2CapHg665xsmtdVMTBQY4uDZlxvb3qCo5ZwKh9kG4LT6_I5IhlJH7aGhyx" +
  "XFvUK-DWNmoudF8NAco9_h9iaGNj8q2ethFkMLs91kzk2PAcDTW9gb54h4FRWyuXpoQ\",\"e\":\"AQAB\",\"d\":\"Eq5xpGn" +
  "NCivDflJsRQBXHx1hdR1k6Ulwe2JZD50LpXyWPEAeP88vLNO97IjlA7_GQ5sLKMgvfTeXZx9SE-7YwVol2NXOoAJe46sui395IW_" +
  "GO-pWJ1O0BkTGoVEn2bKVRUCgu-GjBVaYLU6f3l9kJfFNS3E0QbVdxzubSu3Mkqzjkn439X0M_V51gfpRLI9JYanrC4D4qAdGcop" +
  "V_0ZHHzQlBjudU2QvXt4ehNYTCBr6XCLQUShb1juUO1ZdiYoFaFQT5Tw8bGUl_x_jTj3ccPDVZFD9pIuhLhBOneufuBiB4cS98l2" +
  "SR_RQyGWSeWjnczT0QU91p1DhOVRuOopznQ\",\"p\":\"4BzEEOtIpmVdVEZNCqS7baC4crd0pqnRH_5IB3jw3bcxGn6QLvnEtf" +
  "dUdiYrqBdss1l58BQ3KhooKeQTa9AB0Hw_Py5PJdTJNPY8cQn7ouZ2KKDcmnPGBY5t7yLc1QlQ5xHdwW1VhvKn-nXqhJTBgIPgtl" +
  "dC-KDV5z-y2XDwGUc\",\"q\":\"uQPEfgmVtjL0Uyyx88GZFF1fOunH3-7cepKmtH4pxhtCoHqpWmT8YAmZxaewHgHAjLYsp1ZS" +
  "e7zFYHj7C6ul7TjeLQeZD_YwD66t62wDmpe_HlB-TnBA-njbglfIsRLtXlnDzQkv5dTltRJ11BKBBypeeF6689rjcJIDEz9RWdc" +
  "\",\"dp\":\"BwKfV3Akq5_MFZDFZCnW-wzl-CCo83WoZvnLQwCTeDv8uzluRSnm71I3QCLdhrqE2e9YkxvuxdBfpT_PI7Yz-FOK" +
  "nu1R6HsJeDCjn12Sk3vmAktV2zb34MCdy7cpdTh_YVr7tss2u6vneTwrA86rZtu5Mbr1C1XsmvkxHQAdYo0\",\"dq\":\"h_96-" +
  "mK1R_7glhsum81dZxjTnYynPbZpHziZjeeHcXYsXaaMwkOlODsWa7I9xXDoRwbKgB719rrmI2oKr6N3Do9U0ajaHF-NKJnwgjMd2" +
  "w9cjz3_-kyNlxAr2v4IKhGNpmM5iIgOS1VZnOZ68m6_pbLBSp3nssTdlqvd0tIiTHU\",\"qi\":\"IYd7DHOhrWvxkwPQsRM2tO" +
  "grjbcrfvtQJipd-DlcxyVuuM9sQLdgjVk2oy26F0EmpScGLq2MowX7fhd_QJQ3ydy5cY7YIBi87w93IKLEdfnbJtoOPLUW0ITrJR" +
  "eOgo1cq9SbsxYawBgfp_gh6A5603k2-ZQwVK0JKSHuLFkuQ3U\"}"
)

RS256_INPUT = (
  "eyJhbGciOiJSUzI1NiJ9.eyJpc3MiOiJqb2UiLA0KICJleHAiOjEzMDA4MTkzODAsDQogImh0dHA6Ly9leGFtcGxlLmNvbS9pc19" +
  "yb290Ijp0cnVlfQ"
)

RS256_SIG = (
  "cC4hiUPoj9Eetdgtv3hF80EGrhuB__dzERat0XF9g2VtQgr9PJbu3XOiZj5RZmh7AAuHIm4Bh-0Qc_lF5YKt_O8W2Fp5jujGbds9" +
  "uJdbF9CUAr7t1dnZcAcQjbKBYNX4BAynRFdiuB--f_nZLgrnbyTyWzO75vRK5h6xBArLIARNPvkSjtQBMHlb1L07Qe7K0GarZRmB" +
  "_eSN9383LcOLn6_dO--xi12jzDwusC-eOkHWEsqtFZESc6BfI7noOPqvhJ1phCnvWh6IeYI2w9QOYEUipUTI8np6LbgGY9Fs98rq" +
  "Vt5AXLIhWkWywlVmtVrBp0igcN_IoypGlUPQGe77Rw"
)

# RFC 7517 §A.1: a JWK Set of an EC and an RSA public key, with use, alg and kid.
RFC7517_PUBLIC = (
  "{\"keys\":[{\"kty\":\"EC\",\"crv\":\"P-256\",\"x\":\"MKBCTNIcKUSDii11ySs3526iDZ8AiTo7Tu6KPAqv7D4\"," +
  "\"y\":\"4Etl6SRW2YiLUrN5vfvVHuhp7x8PxltmWWlbbM4IFyM\",\"use\":\"enc\",\"kid\":\"1\"},{\"kty\":\"RSA" +
  "\",\"n\":\"0vx7agoebGcQSuuPiLJXZptN9nndrQmbXEps2aiAFbWhM78LhWx4cbbfAAtVT86zwu1RK7aPFFxuhDR1L6tSoc_BJ" +
  "ECPebWKRXjBZCiFV4n3oknjhMstn64tZ_2W-5JsGY4Hc5n9yBXArwl93lqt7_RN5w6Cf0h4QyQ5v-65YGjQR0_FDW2QvzqY368QQ" +
  "MicAtaSqzs8KJZgnYb9c7d0zgdAZHzu6qMQvRL5hajrn1n91CbOpbISD08qNLyrdkt-bFTWhAI4vMQFh6WeZu0fM4lFd2NcRwr3X" +
  "PksINHaQ-G_xBniIqbw0Ls1jF44-csFCur-kEgU8awapJzKnqDKgw\",\"e\":\"AQAB\",\"alg\":\"RS256\",\"kid\":\"2" +
  "011-04-29\"}]}"
)

# RFC 7517 §A.2: the private form of the EC key.
RFC7517_EC_PRIVATE = (
  "{\"kty\":\"EC\",\"crv\":\"P-256\",\"x\":\"MKBCTNIcKUSDii11ySs3526iDZ8AiTo7Tu6KPAqv7D4\",\"y\":\"4Etl" +
  "6SRW2YiLUrN5vfvVHuhp7x8PxltmWWlbbM4IFyM\",\"d\":\"870MB6gfuTJ4HtUnUvYMyJpr5eUZNP4Bk43bVdj3eAE\",\"us" +
  "e\":\"enc\",\"kid\":\"1\"}"
)

# RFC 7517 §A.3: symmetric keys, which OpenSSL.PKey does not hold.
RFC7517_OCT = (
  "{\"keys\":[{\"kty\":\"oct\",\"alg\":\"A128KW\",\"k\":\"GawgguFyGrWKav7AX4VKUg\"},{\"kty\":\"oct\",\"" +
  "k\":\"AyM1SysPpbyDfgZld3umj1qzKObwVMkoqQ-EstJQLr_T-1qS0gZH75aKtMN3Yj0iPS4hcgUuTwjAzZr1Z9CAow\",\"kid" +
  "\":\"HMAC key used in JWS spec Appendix A.1 example\"}]}"
)

# RFC 8037 §A.1 and §A.4: the key of RFC 8032 §7.1 TEST 1 and its EdDSA JWS.
ED25519_JWK = (
  "{\"kty\":\"OKP\",\"crv\":\"Ed25519\",\"x\":\"11qYAYKxCrfVS_7TyWQHOg7hcvPapiMlrwIaaPcHURo\",\"d\":\"n" +
  "WGxne_9WmC6hEr0kuwsxERJxWl7MmkZcDusAxyuf2A\"}"
)

EDDSA_INPUT = "eyJhbGciOiJFZERTQSJ9.RXhhbXBsZSBvZiBFZDI1NTE5IHNpZ25pbmc"

EDDSA_SIG = "hgyY0il_MGCjP0JzlnLWG1PPOt7-09PGcvMg3AIbQR6dWbhijcNR4ki4iylGjg5BhVsPt9g7sVvpAr_MuM0KAg"

# RFC 8037 §A.6: Bob's public key, the ephemeral secret, its public JWK and the shared Z.
X25519_BOB = (
  "{\"kty\":\"OKP\",\"crv\":\"X25519\",\"kid\":\"Bob\",\"x\":\"3p7bfXt9wbTTW2HC7OQ1Nz-DQ8hbeGdNrfx-FG-I" +
  "K08\"}"
)

EPHEMERAL_HEX = "77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a"

EPHEMERAL_JWK = "{\"kty\":\"OKP\",\"crv\":\"X25519\",\"x\":\"hSDwCYkwp1R0i33ctD73Wg2_Og0mOBr066SpjqqbTmo\"}"

SHARED_HEX = "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742"

# The private scalar 1 on P-256: its public point is the generator, and d is 31 zero bytes and a 1, which a JWK keeps.
ONE_JWK = (
  "{\"kty\":\"EC\",\"crv\":\"P-256\",\"x\":\"axfR8uEsQkf4vOblY6RA8ncDfYEt6zOg9KE5RdiYwpY\"," +
  "\"y\":\"T-NC4v4af5uO5-tKfA-eFivOM1drMV7Oy7ZAaDe_UfU\",\"d\":\"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAE\"}"
)

def jwk(text: String) -> JSON.Value = JSON.parse(text).unwrap!

def b64(text: String) -> Bytes = Base64.urlsafe_decode64(text).unwrap!

def b64_text(data: Bytes) -> String = Base64.urlsafe_encode64(data, padding: false)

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

# A JWK of the RFC 7515 ES256 key with member name set to value (a JSON text), or without it for "".
def es256_with(name: String, value: String) -> JSON.Value
  members = [
    "\"kty\":\"EC\"", "\"crv\":\"P-256\"", "\"x\":\"f83OJ3D2xF1Bg8vub9tLe1gHMzV76e8Tus9uPHvRVEU\"",
    "\"y\":\"x_FEzRu9m36HLN_tue659LNpXW6pCyStikYjKIWI5a0\"",
  ]

  kept = members.select do |m| !m.start_with?("\"#{name}\":") end
  return jwk("{#{kept.join(",")}}") if value == ""

  jwk("{#{(kept + ["\"#{name}\":#{value}"]).join(",")}}")
end

# The first count members of the RFC 7515 RS256 key (3 is the public key), with those of changes in place of its own.
def rsa_with(changes: Map[String, String], count: Int) -> JSON.Value
  base = jwk(RS256_JWK)
  names = ["kty", "n", "e", "d", "p", "q", "dp", "dq", "qi"].take(count)
  members: Map[String, String] = {}
  for name in names
    members = members.put(name, changes.get(name, JSON.string(base.get(name).unwrap!).unwrap!))
  end
  jwk(JSON.encode(members))
end

def rsa_member(name: String) -> String = JSON.string(jwk(RS256_JWK).get(name).unwrap!).unwrap!

def b64_of(count: Int, byte: Int) -> String = b64_text(Bytes.from_list(List.repeat(byte, count)).unwrap!)

def main() -> Void
  ec = OpenSSL.PKey.from_jwk(jwk(ES256_JWK)).unwrap!
  _ = IO.inspect(ec)
  _ = IO.inspect(ec.public_key)
  input = ES256_INPUT.bytes
  puts("es256 rfc #{ec.verify_jws(b64(ES256_SIG), input)} public #{ec.public_key.verify_jws(b64(ES256_SIG), input)}")
  puts("es256 tampered #{ec.verify_jws(flip(b64(ES256_SIG), 40), input)} #{ec.verify_jws(b64(ES256_SIG), "x".bytes)}")
  raw = ec.sign_jws(input)
  der = ec.sign(input)
  puts("es256 signed #{raw.size} #{ec.verify_jws(raw, input)} der #{ec.verify(der, input)}")
  puts("forms crossed #{ec.verify(raw, input)} #{ec.verify_jws(der, input)}")
  short = ec.verify_jws(raw.take(63), input)
  puts("raw sizes #{short} #{ec.verify_jws(raw + hex("00"), input)} #{ec.verify_jws("".bytes, input)}")
  puts("zero r||s #{ec.verify_jws(Bytes.from_list(List.repeat(0, 64)).unwrap!, input)}")
  puts("es256 export #{JSON.encode(ec.private_to_jwk.unwrap!) == ES256_JWK}")
  one = OpenSSL.PKey.from_jwk(jwk(ONE_JWK)).unwrap!
  puts("scalar 1 export #{JSON.encode(one.private_to_jwk.unwrap!) == ONE_JWK}")
  again = OpenSSL.PKey.from_jwk(ec.private_to_jwk.unwrap!).unwrap!
  puts("es256 again #{again.private_to_pem.unwrap! == ec.private_to_pem.unwrap!}")

  rsa = OpenSSL.PKey.from_jwk(jwk(RS256_JWK)).unwrap!
  _ = IO.inspect(rsa)
  puts("rs256 #{b64_text(rsa.sign(RS256_INPUT.bytes)) == RS256_SIG}")
  puts("rs256 export #{JSON.encode(rsa.private_to_jwk.unwrap!) == RS256_JWK}")
  rsa_public = OpenSSL.PKey.from_jwk(rsa.public_to_jwk.unwrap!).unwrap!
  puts("rs256 public #{rsa_public.verify(b64(RS256_SIG), RS256_INPUT.bytes)} #{rsa_public.private?}")

  keys = jwk(RFC7517_PUBLIC).get("keys").unwrap!
  for i in 0..1
    key = OpenSSL.PKey.from_jwk(keys.at(i).unwrap!).unwrap!
    puts("rfc7517 #{key.algorithm} #{JSON.encode(key.public_to_jwk.unwrap!)}")
  end
  ec_private = OpenSSL.PKey.from_jwk(jwk(RFC7517_EC_PRIVATE)).unwrap!
  puts("rfc7517 private #{JSON.encode(ec_private.private_to_jwk.unwrap!)}")

  ed = OpenSSL.PKey.from_jwk(jwk(ED25519_JWK)).unwrap!
  puts("eddsa #{b64_text(ed.sign(EDDSA_INPUT.bytes)) == EDDSA_SIG}")
  puts("eddsa export #{JSON.encode(ed.private_to_jwk.unwrap!) == ED25519_JWK}")
  puts("rfc8032 test 1 #{OpenSSL.Digest.hexencode(ed.raw_private_key.unwrap!)}")
  ed_public = OpenSSL.PKey.from_jwk(ed.public_to_jwk.unwrap!).unwrap!
  puts("eddsa public #{ed_public.verify(b64(EDDSA_SIG), EDDSA_INPUT.bytes)}")
  puts("eddsa public jwk #{JSON.encode(ed_public.public_to_jwk.unwrap!)}")
  bob = OpenSSL.PKey.from_jwk(jwk(X25519_BOB)).unwrap!
  ephemeral = OpenSSL.PKey.new_raw_private_key("X25519", hex(EPHEMERAL_HEX)).unwrap!
  puts("x25519 epk #{JSON.encode(ephemeral.public_to_jwk.unwrap!) == EPHEMERAL_JWK}")
  puts("x25519 z #{OpenSSL.Digest.hexencode(ephemeral.derive(bob).unwrap!) == SHARED_HEX}")

  show("oct", OpenSSL.PKey.from_jwk(jwk(RFC7517_OCT).get("keys").unwrap!.at(0).unwrap!))
  show("not an object", OpenSSL.PKey.from_jwk(jwk("[1]")))
  show("no kty", OpenSSL.PKey.from_jwk(es256_with("kty", "")))
  show("kty RSA", OpenSSL.PKey.from_jwk(es256_with("kty", "\"RSA\"")))
  show("kty ec", OpenSSL.PKey.from_jwk(es256_with("kty", "\"ec\"")))
  show("crv P-384", OpenSSL.PKey.from_jwk(es256_with("crv", "\"P-384\"")))
  show("alg ES256", OpenSSL.PKey.from_jwk(es256_with("alg", "\"ES256\"")))
  show("alg ES384", OpenSSL.PKey.from_jwk(es256_with("alg", "\"ES384\"")))
  show("alg RS256", OpenSSL.PKey.from_jwk(es256_with("alg", "\"RS256\"")))
  show("alg not a string", OpenSSL.PKey.from_jwk(es256_with("alg", "256")))
  show("no y", OpenSSL.PKey.from_jwk(es256_with("y", "")))
  show("y a number", OpenSSL.PKey.from_jwk(es256_with("y", "1")))
  show("y padded", OpenSSL.PKey.from_jwk(es256_with("y", "\"x_FEzRu9m36HLN_tue659LNpXW6pCyStikYjKIWI5a0=\"")))
  show("y base64", OpenSSL.PKey.from_jwk(es256_with("y", "\"x/FEzRu9m36HLN/tue659LNpXW6pCyStikYjKIWI5a0\"")))
  show("y short", OpenSSL.PKey.from_jwk(es256_with("y", "\"x_FEzRu9m36HLN_tue659LNpXW6pCyStikYjKIWI5Q\"")))
  show("y spare bits", OpenSSL.PKey.from_jwk(es256_with("y", "\"x_FEzRu9m36HLN_tue659LNpXW6pCyStikYjKIWI5a1\"")))
  show("y off curve", OpenSSL.PKey.from_jwk(es256_with("y", "\"x_FEzRu9m36HLN_tue659LNpXW6pCyStikYjKIWI5a4\"")))
  show("d of another key", OpenSSL.PKey.from_jwk(es256_with("d", "\"870MB6gfuTJ4HtUnUvYMyJpr5eUZNP4Bk43bVdj3eAE\"")))
  show("okp crv P-256", OpenSSL.PKey.from_jwk(jwk(ED25519_JWK.replace("Ed25519", "P-256"))))
  show("x25519 alg EdDSA", OpenSSL.PKey.from_jwk(jwk(X25519_BOB.replace("\"kid\"", "\"alg\":\"EdDSA\",\"kid\""))))
  show("ed25519 x of another key", OpenSSL.PKey.from_jwk(jwk(ED25519_JWK.replace("11qY", "21qY"))))
  show("rsa no qi", OpenSSL.PKey.from_jwk(jwk(RS256_JWK.replace("\"qi\"", "\"q1\""))))
  show("rsa oth", OpenSSL.PKey.from_jwk(jwk(RS256_JWK.replace("\"kty\"", "\"oth\":[],\"kty\""))))
  for alg in ["RSA-OAEP", "RSA-OAEP-256", "RSA1_5"]
    show("rsa alg #{alg}", OpenSSL.PKey.from_jwk(jwk(RS256_JWK.replace("\"kty\"", "\"alg\":\"#{alg}\",\"kty\""))))
  end
  show("rsa rebuilt private", OpenSSL.PKey.from_jwk(rsa_with({}, 9)))
  show("rsa rebuilt public", OpenSSL.PKey.from_jwk(rsa_with({}, 3)))
  show("rsa p 0", OpenSSL.PKey.from_jwk(rsa_with({"p": "AA"}, 9)))
  show("rsa q 0", OpenSSL.PKey.from_jwk(rsa_with({"q": "AA"}, 9)))
  show("rsa d 1", OpenSSL.PKey.from_jwk(rsa_with({"d": "AQ"}, 9)))
  show("rsa d dp dq 1", OpenSSL.PKey.from_jwk(rsa_with({"d": "AQ", "dp": "AQ", "dq": "AQ"}, 9)))
  show("rsa e of another d", OpenSSL.PKey.from_jwk(rsa_with({"e": "AQAD"}, 9)))
  show("rsa p q swapped", OpenSSL.PKey.from_jwk(rsa_with({"p": rsa_member("q"), "q": rsa_member("p")}, 9)))
  show("rsa dp of q", OpenSSL.PKey.from_jwk(rsa_with({"dp": rsa_member("dq")}, 9)))
  show("rsa dq of p", OpenSSL.PKey.from_jwk(rsa_with({"dq": rsa_member("dp")}, 9)))
  show("rsa qi mismatched", OpenSSL.PKey.from_jwk(rsa_with({"qi": rsa_member("dp")}, 9)))
  for e in ["AQ", "Ag", "BA"]
    show("rsa e #{e}", OpenSSL.PKey.from_jwk(rsa_with({"e": e}, 3)))
  end
  n = b64(rsa_member("n"))
  even = b64_text(n.take(n.size - 1) + Bytes.from_list([Int.bit_and(n[n.size - 1], 254)]).unwrap!)
  show("rsa n even", OpenSSL.PKey.from_jwk(rsa_with({"n": even}, 3)))
  show("rsa n leading zero", OpenSSL.PKey.from_jwk(rsa_with({"n": b64_text(hex("00") + n)}, 3)))
  show("rsa 16384 bits", OpenSSL.PKey.from_jwk(rsa_with({"n": b64_of(2048, 255)}, 3)))
  show(
    "rsa 16385 bits",
    OpenSSL.PKey.from_jwk(rsa_with({"n": b64_text(Bytes.from_list([1] + List.repeat(255, 2048)).unwrap!)}, 3)),
  )

  show("ec d 31 bytes", OpenSSL.PKey.from_jwk(es256_with("d", "\"#{b64_of(31, 1)}\"")))
  show("ec d 33 bytes", OpenSSL.PKey.from_jwk(es256_with("d", "\"#{b64_of(33, 1)}\"")))
  x_long = b64_text(b64("f83OJ3D2xF1Bg8vub9tLe1gHMzV76e8Tus9uPHvRVEU") + hex("01"))
  show("ec x 33 bytes", OpenSSL.PKey.from_jwk(es256_with("x", "\"#{x_long}\"")))
  show(
    "ec d short form",
    OpenSSL.PKey.from_jwk(jwk(ONE_JWK.replace("AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAE", "AQ"))),
  )

  n_1024 = b64_text(Bytes.from_list(List.repeat(255, 128)).unwrap!)
  show("rsa 1024 bits", OpenSSL.PKey.from_jwk(jwk("{\"kty\":\"RSA\",\"n\":\"#{n_1024}\",\"e\":\"AQAB\"}")))
  show("private of public", ec.public_key.private_to_jwk)
end
