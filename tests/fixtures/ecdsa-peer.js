// The independent peer of tests/fixtures/pkey-peer.agc for the ECDSA P-256 test of
// tests/test_vm_crypto.py: it reads a JSON document of cases on stdin and prints, as JSON,
// the answer to each with Node's crypto (SHA-256, DER signatures): "keygen" makes a P-256
// keypair (PKCS#8 and SPKI PEM), "sign" signs data_hex with a private PEM, "verify" checks
// sig_hex over data_hex with a public PEM, and "public" gives the SPKI PEM of a private PEM.
"use strict";
const crypto = require("crypto");

function answer(c) {
  switch (c.op) {
    case "keygen": {
      const { privateKey, publicKey } = crypto.generateKeyPairSync("ec", { namedCurve: "P-256" });
      return {
        priv_pem: privateKey.export({ type: "pkcs8", format: "pem" }),
        pub_pem: publicKey.export({ type: "spki", format: "pem" }),
      };
    }
    case "sign":
      return { sig: crypto.sign("sha256", Buffer.from(c.data_hex, "hex"), c.pem).toString("hex") };
    case "verify":
      return {
        verified: crypto.verify("sha256", Buffer.from(c.data_hex, "hex"), c.pem, Buffer.from(c.sig_hex, "hex")),
      };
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
