# Peer program for tests/test_vm_crypto.py: OpenSSL.PKey operations described
# as JSON on stdin (RFC 8032 vectors, PEM verify and sign, generate and sign,
# with a digest and PKCS#1 v1.5 or PSS for RSA), checked against the openssl CLI
# and Node's crypto.
struct Case
  op: String
  alg: String
  key_hex: String
  pub_hex: String
  pem: String
  data_hex: String
  sig_hex: String
  digest: String
  pss: Bool
end

struct Input
  cases: List[Case]
end

def hex(s: String) -> Bytes = OpenSSL.Digest.hexdecode(s).unwrap!

def to_hex(b: Bytes) -> String = OpenSSL.Digest.hexencode(b)

def sign(c: Case, key: OpenSSL.PKey, data: Bytes) -> Bytes
  return key.sign_pss(data, digest: c.digest) if c.pss

  key.sign(data, digest: c.digest)
end

def verify(c: Case, key: OpenSSL.PKey, sig: Bytes, data: Bytes) -> Bool
  return key.verify_pss(sig, data, digest: c.digest) if c.pss

  key.verify(sig, data, digest: c.digest)
end

def run_case(c: Case) -> Map[String, String]
  if c.op == "vector"
    priv = OpenSSL.PKey.new_raw_private_key("Ed25519", hex(c.key_hex)).unwrap!
    pub = OpenSSL.PKey.new_raw_public_key("Ed25519", hex(c.pub_hex)).unwrap!
    data = hex(c.data_hex)
    sig = priv.sign(data)
    derived = priv.raw_public_key.unwrap!
    return {"pub": to_hex(derived), "sig": to_hex(sig), "verified": "#{pub.verify(sig, data)}"}
  elsif c.op == "verify_pem"
    pub = OpenSSL.PKey.read(c.pem).unwrap!
    ok_sig = verify(c, pub, hex(c.sig_hex), hex(c.data_hex))
    return {"verified": "#{ok_sig}"}
  elsif c.op == "sign_pem"
    priv = OpenSSL.PKey.read(c.pem).unwrap!
    return {"sig": to_hex(sign(c, priv, hex(c.data_hex)))}
  elsif c.op == "sign_gen"
    priv = OpenSSL.PKey.generate_key(c.alg).unwrap!
    pub = priv.public_key
    sig = sign(c, priv, hex(c.data_hex))
    return {"pub_pem": pub.public_to_pem.unwrap!, "priv_pem": priv.private_to_pem.unwrap!, "sig": to_hex(sig)}
  end
  {"error": "unknown op"}
end

def main() -> Void
  input = JSON.decode(IO.read(), Input).unwrap!
  puts(JSON.encode(input.cases.map do |c| run_case(c) end))
end
