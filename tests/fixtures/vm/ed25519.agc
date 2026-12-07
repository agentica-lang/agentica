# Ed25519 keys and signatures on OpenSSL (RFC 8032 §7.1 known-answer vectors,
# key generation, raw and PEM PKCS#8/SPKI import and export, inspect with no
# secret bytes, signature checks, and crypto.key error Results).
EC_PUBLIC = (
  "-----BEGIN PUBLIC KEY-----\n" +
  "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAE8jYY7B3cBYRjm9JF+IwdZzSlAkB2\n" +
  "n+Wp2aTddxxDUnM7mgQ6btekhuBpxfVQ+5IW/C6Kf7Jx95klnHC4+kGPIg==\n" +
  "-----END PUBLIC KEY-----\n"
)
EC_PRIVATE = (
  "-----BEGIN PRIVATE KEY-----\n" +
  "MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQg87Ngr4zVVZKIIi1z\n" +
  "qEFFjiyoPZ+IZao3MjyGjf50f1mhRANCAATyNhjsHdwFhGOb0kX4jB1nNKUCQHaf\n" +
  "5anZpN13HENSczuaBDpu16SG4GnF9VD7khb8Lop/snH3mSWccLj6QY8i\n" +
  "-----END PRIVATE KEY-----\n"
)

def hex(text: String) -> Bytes
  return OpenSSL.Digest.hexdecode(text).unwrap!
end

def flip(data: Bytes, index: Int) -> Bytes
  return data.take(index) + Bytes.from_list([Int.bit_xor(data[index], 1)]).unwrap! + data.drop(index + 1)
end

def check_vector(label: String, priv_hex: String, pub_hex: String, msg: Bytes, sig_hex: String) -> Void
  priv = OpenSSL.PKey.new_raw_private_key("Ed25519", hex(priv_hex)).unwrap!
  pub = OpenSSL.PKey.new_raw_public_key("Ed25519", hex(pub_hex)).unwrap!
  derived_pub = priv.public_key
  sig = priv.sign(msg)
  ok_pub = priv.raw_public_key.unwrap! == hex(pub_hex)
  ok_priv = priv.raw_private_key.unwrap! == hex(priv_hex)
  ok_sig = OpenSSL.Digest.hexencode(sig) == sig_hex
  ok_ver = pub.verify(sig, msg)
  ok_derived = derived_pub.verify(sig, msg)
  ok_pair = priv.verify(sig, msg)
  puts("#{label} #{ok_pub} #{ok_priv} #{ok_sig} #{ok_ver} #{ok_derived} #{ok_pair}")
end

def shape_error[T](label: String, r: Result[T]) -> Void
  case r
    ok(_) -> puts("#{label} ok")
    error(e) -> puts("#{label} error kind=#{e.kind}")
  end
end

def main() -> Void
  # RFC 8032 §7.1 TEST 1, TEST 2, TEST 3, and TEST SHA(abc).
  check_vector(
    "tv1",
    "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
    "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a",
    "".bytes,
    "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155" +
    "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b",
  )
  check_vector(
    "tv2",
    "4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
    "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c",
    hex("72"),
    "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da" +
    "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00",
  )
  check_vector(
    "tv3",
    "c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7",
    "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025",
    hex("af82"),
    "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac" +
    "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a",
  )
  check_vector(
    "tv_sha_abc",
    "833fe62409237b9d62ec77587520911e9a759cec1d19755b7da901b96dca3d42",
    "ec172b93ad5e563bf4932c70e1245034c35467ef2efd4d64ebf819683467e2bf",
    OpenSSL.Digest.sha512("abc".bytes),
    "dc2a4459e7369633a52b1bf277839a00201009a3efbf3ecb69bea2186c26b589" +
    "09351fc9ac90b3ecfdfbc7c66431e0303dca179c138ac17ad9bef1177331a704",
  )

  # Generate keypair, inspect without secrets, PEM roundtrip, and verification failures.
  gen = OpenSSL.PKey.generate_key("Ed25519").unwrap!
  pub = gen.public_key
  puts("gen #{gen.algorithm} priv=#{gen.private?} pub=#{pub.private?}")
  _ = IO.inspect(gen)
  _ = IO.inspect(pub)
  puts("raw sizes #{gen.raw_private_key.unwrap!.size} #{pub.raw_public_key.unwrap!.size}")

  priv_pem = gen.private_to_pem.unwrap!
  pub_pem = pub.public_to_pem.unwrap!
  re_priv = OpenSSL.PKey.read(priv_pem).unwrap!
  re_pub = OpenSSL.PKey.read(pub_pem).unwrap!
  msg = "hello agentica".bytes
  sig = re_priv.sign(msg)
  same_raw = re_priv.raw_private_key.unwrap! == gen.raw_private_key.unwrap!
  puts("pem roundtrip #{re_pub.verify(sig, msg)} #{same_raw} #{re_priv.private?} #{re_pub.private?}")
  puts("bad msg #{re_pub.verify(sig, "hello!".bytes)}")
  puts("bad sig #{re_pub.verify(flip(sig, 0), msg)}")
  puts("short sig #{re_pub.verify(sig.take(63), msg)}")
  puts("long sig #{re_pub.verify(sig + hex("00"), msg)}")

  # Key import/export error Results.
  shape_error("bad alg", OpenSSL.PKey.generate_key("DSA"))
  shape_error("bad raw alg", OpenSSL.PKey.new_raw_private_key("RSA", hex("00" * 32)))
  shape_error("priv 31", OpenSSL.PKey.new_raw_private_key("Ed25519", hex("00" * 31)))
  shape_error("pub 33", OpenSSL.PKey.new_raw_public_key("Ed25519", hex("00" * 33)))
  shape_error("raw priv on pub", pub.raw_private_key)
  shape_error("pem priv on pub", pub.private_to_pem)
  shape_error("empty pem", OpenSSL.PKey.read(""))
  shape_error("bad pem", OpenSSL.PKey.read("not a pem"))
  ec_pub = OpenSSL.PKey.read(EC_PUBLIC).unwrap!
  ec_priv = OpenSSL.PKey.read(EC_PRIVATE).unwrap!
  _ = IO.inspect(ec_pub)
  _ = IO.inspect(ec_priv)
  shape_error("ec raw pub", ec_pub.raw_public_key)
  shape_error("ec raw priv", ec_priv.raw_private_key)
end
