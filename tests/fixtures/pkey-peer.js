// The independent peer of tests/fixtures/pkey-peer.agc for the ECDSA P-256, RSA and key agreement tests of
// tests/test_vm_crypto.py: it reads a JSON document of cases on stdin and prints, as JSON, the
// answer to each with Node's crypto. "keygen" makes a keypair (PKCS#8 and SPKI PEM): kind "ec"
// (P-256, the default) or "rsa" (2048 bits, public exponent `exponent` or 65537). "sign" signs
// data_hex with a private PEM, "verify" checks sig_hex over data_hex with a public PEM, both with
// digest (default SHA256; ECDSA in DER, RSA in PKCS#1 v1.5, or PSS when pss is true, with a salt
// of `salt` bytes or, by default, as long as the digest), and "public" gives the SPKI PEM of a
// private PEM. Key agreement: "keygen" with kind "x25519", and "derive" gives the shared
// secret of a private PEM and the public PEM peer_pem (crypto.diffieHellman).
"use strict";
const crypto = require("crypto");

function key(c) {
  if (!c.pss) return c.pem;
  return { key: c.pem, padding: crypto.constants.RSA_PKCS1_PSS_PADDING,
           saltLength: c.salt ?? crypto.constants.RSA_PSS_SALTLEN_DIGEST };
}

function answer(c) {
  const digest = c.digest || "SHA256";
  switch (c.op) {
    case "keygen": {
      const options = c.kind === "rsa" ? { modulusLength: 2048, publicExponent: c.exponent || 65537 }
                    : c.kind === "x25519" ? {} : { namedCurve: "P-256" };
      const { privateKey, publicKey } = crypto.generateKeyPairSync(c.kind || "ec", options);
      return {
        priv_pem: privateKey.export({ type: "pkcs8", format: "pem" }),
        pub_pem: publicKey.export({ type: "spki", format: "pem" }),
      };
    }
    case "sign":
      return { sig: crypto.sign(digest, Buffer.from(c.data_hex, "hex"), key(c)).toString("hex") };
    case "verify":
      return {
        verified: crypto.verify(digest, Buffer.from(c.data_hex, "hex"), key(c), Buffer.from(c.sig_hex, "hex")),
      };
    case "derive": {
      const secret = crypto.diffieHellman({
        privateKey: crypto.createPrivateKey(c.pem), publicKey: crypto.createPublicKey(c.peer_pem),
      });
      return { secret: secret.toString("hex") };
    }
    case "public":
      return { pub_pem: crypto.createPublicKey(c.pem).export({ type: "spki", format: "pem" }) };
    default:
      throw new Error(`unknown op ${c.op}`);
  }
}

let input = "";
process.stdin.setEncoding("utf8");
process.stdin.on("data", (chunk) => { input += chunk; });
process.stdin.on("end", () => {
  process.stdout.write(JSON.stringify(JSON.parse(input).cases.map(answer)) + "\n");
});
