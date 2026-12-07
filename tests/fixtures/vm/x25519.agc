# X25519 and ECDH P-256 key agreement on OpenSSL: the RFC 7748 §6.1 and RFC
# 5903 §8.1 shared secrets, generated keys agree both ways, and a low-order
# X25519 peer (an all-zero secret) or a raw key of the wrong size is a crypto.key
# error.
ALICE_PRIVATE = "77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a"
ALICE_PUBLIC = "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a"
BOB_PRIVATE = "5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb"
BOB_PUBLIC = "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f"

# The RFC 5903 §8.1 private scalars i and r as PKCS#8 keys without the public point.
ECDH_I = (
  "-----BEGIN PRIVATE KEY-----\n" +
  "MEECAQAwEwYHKoZIzj0CAQYIKoZIzj0DAQcEJzAlAgEBBCDIjwH1ENmsP3Ciktqi\n" +
  "MW3lROmquK/oQEnGKpxXhi0UMw==\n" +
  "-----END PRIVATE KEY-----\n"
)
ECDH_R = (
  "-----BEGIN PRIVATE KEY-----\n" +
  "MEECAQAwEwYHKoZIzj0CAQYIKoZIzj0DAQcEJzAlAgEBBCDG75xdeK4BKgERZKyz\n" +
  "l84giGhdjwa/m+Cyg6tGR2vuUw==\n" +
  "-----END PRIVATE KEY-----\n"
)

# Points of small order on Curve25519 and its twist, and p - 1 and p + 1 (which reduce to such points).
LOW_ORDER = [
  "0000000000000000000000000000000000000000000000000000000000000000",
  "0100000000000000000000000000000000000000000000000000000000000000",
  "e0eb7a7c3b41b8ae1656e3faf19fc46ada098deb9c32b1fd866205165f49b800",
  "5f9c95bca3508c24b1d0b1559c83ef5b04445cc4581c8e86d8224eddd09f1157",
  "ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
  "eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
]

def hex(text: String) -> Bytes = OpenSSL.Digest.hexdecode(text).unwrap!

def to_hex(data: Bytes) -> String = OpenSSL.Digest.hexencode(data)

def outcome[T](r: Result[T]) -> String
  case r
    ok(_) -> "ok"
    error(e) -> "error kind=#{e.kind}"
  end
end

def show(label: String, r: Result[Bytes]) -> Void
  case r
    ok(secret) -> puts("#{label} #{to_hex(secret)}")
    error(_) -> puts("#{label} #{outcome(r)}")
  end
end

def main() -> Void
  alice = OpenSSL.PKey.new_raw_private_key("X25519", hex(ALICE_PRIVATE)).unwrap!
  bob = OpenSSL.PKey.new_raw_private_key("X25519", hex(BOB_PRIVATE)).unwrap!
  bob_public = OpenSSL.PKey.new_raw_public_key("X25519", hex(BOB_PUBLIC)).unwrap!
  _ = IO.inspect(alice)
  _ = IO.inspect(bob_public)
  puts("public #{to_hex(alice.raw_public_key.unwrap!) == ALICE_PUBLIC} #{bob_public.private?}")
  show("alice", alice.derive(bob_public))
  # The peer's private key is never read: a private handle works as the peer too.
  show("bob", bob.derive(alice))

  gen = OpenSSL.PKey.generate_key("X25519").unwrap!
  other = OpenSSL.PKey.generate_key("x25519").unwrap!
  _ = IO.inspect(gen)
  agreed = gen.derive(other.public_key).unwrap!
  puts("generated #{gen.algorithm} #{agreed == other.derive(gen.public_key).unwrap!} #{agreed.size}")
  from_pem = OpenSSL.PKey.read(gen.private_to_pem.unwrap!).unwrap!
  puts("pem #{from_pem.derive(other).unwrap! == agreed}")

  i = OpenSSL.PKey.read(ECDH_I).unwrap!
  r = OpenSSL.PKey.read(ECDH_R).unwrap!
  show("ecdh i", i.derive(r.public_key))
  show("ecdh r", r.derive(i))
  e1 = OpenSSL.PKey.generate_key("prime256v1").unwrap!
  e2 = OpenSSL.PKey.generate_key("P-256").unwrap!
  puts("ecdh generated #{e1.derive(e2.public_key).unwrap! == e2.derive(e1.public_key).unwrap!}")

  for point in LOW_ORDER
    show("low order #{point.slice(0, 4)}", alice.derive(OpenSSL.PKey.new_raw_public_key("X25519", hex(point)).unwrap!))
  end
  puts("short private #{outcome(OpenSSL.PKey.new_raw_private_key("X25519", hex("00" * 31)))}")
  puts("long public #{outcome(OpenSSL.PKey.new_raw_public_key("X25519", hex("00" * 33)))}")
  show("ec raw", e1.raw_public_key)
end
