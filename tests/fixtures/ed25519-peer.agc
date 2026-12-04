# Peer program for tests/test_vm_crypto.py: runs RFC 8032 vector checks and
# OpenSSL CLI interop operations described as JSON on stdin.
struct Case
  op: String
  key_hex: String
  pub_hex: String
  pem: String
  data_hex: String
  sig_hex: String
end

struct Input
  cases: List[Case]
end

def hex(s: String) -> Bytes = OpenSSL.Digest.hexdecode(s).unwrap!

def to_hex(b: Bytes) -> String = OpenSSL.Digest.hexencode(b)

def run_case(c: Case) -> Map[String, String]
  if c.op == "vector"
    priv = OpenSSL.PKey.ed25519_from_private_bytes(hex(c.key_hex)).unwrap!
    pub = OpenSSL.PKey.ed25519_from_public_bytes(hex(c.pub_hex)).unwrap!
    data = hex(c.data_hex)
    sig = OpenSSL.PKey.ed25519_sign(priv, data)
    derived = OpenSSL.PKey.raw_public_bytes(priv).unwrap!
    return {
      "pub": to_hex(derived),
      "sig": to_hex(sig),
      "verified": "#{OpenSSL.PKey.ed25519_verify(pub, data, sig)}",
    }
  elsif c.op == "verify_pem"
    pub = OpenSSL.PKey.public_from_pem(c.pem).unwrap!
    ok_sig = OpenSSL.PKey.ed25519_verify(pub, hex(c.data_hex), hex(c.sig_hex))
    return {"verified": "#{ok_sig}"}
  elsif c.op == "sign_gen"
    priv = OpenSSL.PKey.generate_ed25519()
    pub = OpenSSL.PKey.public_key(priv)
    sig = OpenSSL.PKey.ed25519_sign(priv, hex(c.data_hex))
    return {
      "pub_pem": OpenSSL.PKey.public_to_pem(pub).unwrap!,
      "priv_pem": OpenSSL.PKey.private_to_pem(priv).unwrap!,
      "sig": to_hex(sig),
    }
  end
  {"error": "unknown op"}
end

def main() -> Void
  input = JSON.decode(IO.read(), Input).unwrap!
  puts(JSON.encode(input.cases.map do |c| run_case(c) end))
end
