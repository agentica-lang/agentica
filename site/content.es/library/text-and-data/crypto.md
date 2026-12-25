---
title: OpenSSL
weight: 6
description: La familia de integrados OpenSSL. OpenSSL.Digest calcula resúmenes de bytes con MD5, SHA-1, SHA-256 y SHA-512; OpenSSL.HMAC firma bytes con una clave y compara MAC en tiempo constante; OpenSSL.Cipher cifra con AES-256-GCM y Triple DES CBC; OpenSSL.KDF calcula hashes de contraseñas con PBKDF2 y scrypt; OpenSSL.CMAC da los MAC de los formatos de pago; OpenSSL.RSA cifra con una clave pública; OpenSSL.PKey gestiona claves opacas para firmas Ed25519, ECDSA P-256 y RSA y para el acuerdo de claves X25519 y ECDH, leídas y escritas como PEM o JWK, y OpenSSL.Random da bytes aleatorios seguros, hexadecimal y UUID.
source_hash: "d0fca8c3acb4"
---

La VM calcula estos integrados con OpenSSL, la biblioteca que ya usa para TLS; nada está escrito en Agentica. Son los miembros de la familia `OpenSSL`, que se escriben `OpenSSL.Member.function`, y sus nombres y formas siguen a Ruby:

- `OpenSSL.Digest`: los resúmenes criptográficos, como `Digest::SHA256.digest` y `hexdigest` de Ruby.
- `OpenSSL.HMAC`: los MAC, como `OpenSSL::HMAC`, y la comparación en tiempo constante `OpenSSL.HMAC.secure_compare`, como `OpenSSL.secure_compare` de Ruby.
- `OpenSSL.Cipher`: AES-256-GCM, como `OpenSSL::Cipher.new("aes-256-gcm")`, y Triple DES CBC.
- `OpenSSL.KDF`: los hashes de contraseñas, como `OpenSSL::KDF`.
- `OpenSSL.CMAC`: los CMAC de los formatos de pago.
- `OpenSSL.RSA`: cifrado con una clave pública RSA, como `OpenSSL::PKey::RSA`.
- `OpenSSL.PKey`: handles opacos de claves asimétricas, firmas Ed25519, ECDSA P-256 y RSA, acuerdo de claves X25519 y ECDH, y claves JWK, como `OpenSSL::PKey`.
- `OpenSSL.Random`: los números aleatorios seguros, como `SecureRandom` de Ruby.

`OpenSSL` es el único nombre reservado de la familia: `Digest`, `Cipher` o `HMAC` siguen libres para un tipo o un alias de importación del programa. Un miembro que la familia no tiene, como `OpenSSL.Ciphr`, es `CHECK-UNKNOWN-NAME`, y su ayuda lista los miembros.

```agentica {expect="CHECK-UNKNOWN-NAME"}
def main() -> Void
  puts(OpenSSL.Digst.sha256_hexdigest("abc".bytes))
end
```

## Resúmenes criptográficos {#digests}

```signature
OpenSSL.Digest.md5(data: Bytes) -> Bytes
OpenSSL.Digest.md5_hexdigest(data: Bytes) -> String
OpenSSL.Digest.sha1(data: Bytes) -> Bytes
OpenSSL.Digest.sha1_hexdigest(data: Bytes) -> String
OpenSSL.Digest.sha256(data: Bytes) -> Bytes
OpenSSL.Digest.sha256_hexdigest(data: Bytes) -> String
OpenSSL.Digest.sha512(data: Bytes) -> Bytes
OpenSSL.Digest.sha512_hexdigest(data: Bytes) -> String
```

`OpenSSL.Digest.sha256` da el resumen SHA-256 de un [`Bytes`](/library/data-structures/bytes/) como un `Bytes` de 32 bytes. `OpenSSL.Digest.md5`, `OpenSSL.Digest.sha1` y `OpenSSL.Digest.sha512` dan 16, 20 y 64. Cada forma `_hexdigest` da el mismo resumen en hexadecimal en minúsculas, el texto que [`OpenSSL.Digest.hexencode`](/library/text-and-data/base64/#hex) escribe para los bytes. Para calcular el resumen de un texto, usa sus bytes UTF-8 desde `s.bytes`; un `List[Int]` se convierte en un `Bytes` con `Bytes.from_list`.

```agentica
def main() -> Void
  digest = OpenSSL.Digest.sha256("abc".bytes)
  puts(digest.size)
  puts(OpenSSL.Digest.hexencode(digest))
  puts(OpenSSL.Digest.sha256_hexdigest("".bytes))
  puts(OpenSSL.Digest.sha512("abc".bytes).size)
  puts(OpenSSL.Digest.md5_hexdigest("abc".bytes))
  puts(digest == OpenSSL.Digest.sha256("abc".bytes))
end
```

```output
32
ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad
e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855
64
900150983cd24fb0d6963f7d28e17f72
true
```

- MD5 y SHA-1 están rotos para la seguridad: úsalos solo donde un formato los necesite, como ETags, nombres de objetos de git o una API antigua. Usa SHA-256 o SHA-512 para todo lo demás.
- Dos resúmenes se comparan con `==`. `==` no es de tiempo constante: para comprobar un MAC o un token que has recibido, usa [`OpenSSL.HMAC.secure_compare`](#checking-a-mac).
- Un OpenSSL del sistema en modo solo FIPS no tiene MD5 ni SHA-1; `OpenSSL.Digest.md5` y `OpenSSL.Digest.sha1` (y sus formas `_hexdigest`) detienen entonces el programa con `RUNTIME-INTERNAL`. Los binarios de release usan su propio OpenSSL, que tiene los cuatro.
- El tiempo crece con los datos. Una llamada nunca se parte, pero cuenta para el turno de la tarea, así que otras tareas se ejecutan poco después de un resumen grande.
- No necesitan etiqueta de efecto: no leen nada fuera de su argumento.

Un `List[Int]` no es un `Bytes`; conviértelo una vez con `Bytes.from_list`, que da un error para un elemento fuera de 0 a 255.

```agentica {expect="CHECK-TYPE-MISMATCH"}
def main() -> Void
  puts(OpenSSL.Digest.sha256_hexdigest([1, 2]))
end
```

## HMAC {#hmac}

```signature
OpenSSL.HMAC.sha256(key: Bytes, data: Bytes) -> Bytes
OpenSSL.HMAC.sha256_hexdigest(key: Bytes, data: Bytes) -> String
OpenSSL.HMAC.sha512(key: Bytes, data: Bytes) -> Bytes
OpenSSL.HMAC.sha512_hexdigest(key: Bytes, data: Bytes) -> String
OpenSSL.HMAC.secure_compare(bytes: Bytes, other: Bytes) -> Bool
```

`OpenSSL.HMAC.sha256` da el HMAC-SHA256 (RFC 2104) de `data` con `key`: un `Bytes` de 32 bytes. `OpenSSL.HMAC.sha512` da los 64 bytes de HMAC-SHA512. Cada forma `_hexdigest` da el mismo MAC en hexadecimal en minúsculas, como hace `OpenSSL::HMAC.hexdigest("SHA256", key, data)` de Ruby. La clave puede tener cualquier longitud, también vacía; una clave más larga que el bloque del hash (64 bytes para SHA-256, 128 para SHA-512) se resume primero, como dice RFC 2104. Firman payloads de webhooks, JSON Web Tokens con HS256 (el MAC en base64url sin relleno) y URLs firmadas.

```agentica
def main() -> Void
  key = "key".bytes
  data = "The quick brown fox jumps over the lazy dog".bytes
  puts(OpenSSL.HMAC.sha256_hexdigest(key, data))
  puts(OpenSSL.HMAC.sha512(key, data).size)
  puts(Base64.urlsafe_encode64(OpenSSL.HMAC.sha256(key, data), false))
end
```

```output
f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8
64
97yD9DBThCSxMpjmqm-xQ-9NWaFJRhdZl0edvC0aPNg
```

- El tiempo crece con la clave y los datos, como en los resúmenes, y no necesitan etiqueta de efecto.

### Comprobar un MAC {#checking-a-mac}

Para comprobar un MAC, una firma o un token que has recibido, compáralo con el que calculas usando `OpenSSL.HMAC.secure_compare(a, b)`, nunca con `==`. `==` sobre `Bytes` no es de tiempo constante: se detiene en el primer byte distinto, así que su tiempo puede decirle a un atacante cuánto de un MAC falsificado es correcto. `OpenSSL.HMAC.secure_compare` da `true` cuando los dos valores tienen los mismos bytes, en un tiempo que no depende de los bytes ni de dónde difieren: como `OpenSSL.secure_compare` de Ruby, compara los resúmenes SHA-256 de ambos con `CRYPTO_memcmp` de OpenSSL.

```agentica
def main() -> Void
  key = "key".bytes
  body = "{\"event\":\"paid\"}".bytes
  received = OpenSSL.HMAC.sha256(key, body)
  puts(OpenSSL.HMAC.secure_compare(OpenSSL.HMAC.sha256(key, body), received))
  puts(OpenSSL.HMAC.secure_compare(OpenSSL.HMAC.sha256(key, "{}".bytes), received))
  puts(OpenSSL.HMAC.secure_compare(received, received.take(16)))
end
```

```output
true
false
false
```

- Los valores de otra longitud dan `false`. El tiempo crece con las dos longitudes, así que muestra cuánto miden los valores, nunca lo que contienen.
- Para comprobar un MAC en hexadecimal, como el de una cabecera de webhook, decodifícalo primero con [`OpenSSL.Digest.hexdecode`](/library/text-and-data/base64/#hex); un `error` ahí significa un MAC no válido.
- No necesita etiqueta de efecto.

## AES-256-GCM {#aes-256-gcm}

```signature
OpenSSL.Cipher.aes_256_gcm_encrypt(key: Bytes, iv: Bytes, data: Bytes, auth_data: Bytes = "".bytes) -> Result[Bytes]
OpenSSL.Cipher.aes_256_gcm_decrypt(key: Bytes, iv: Bytes, data: Bytes, auth_data: Bytes = "".bytes) -> Result[Bytes]
```

`OpenSSL.Cipher.aes_256_gcm_encrypt` cifra `data` con AES-256-GCM, como hace `OpenSSL::Cipher.new("aes-256-gcm")` de Ruby, y da el texto cifrado con la etiqueta de 16 bytes añadida al final: 16 bytes más que `data`. `OpenSSL.Cipher.aes_256_gcm_decrypt` deshace esa forma. Solo da el texto en claro cuando la etiqueta coincide con la clave, el IV, el texto cifrado y `auth_data`; cualquier cambio da un `error`, y nada del texto en claro. `auth_data` se autentica pero no se cifra: una cabecera, un id de registro o una versión que el receptor lee en claro y no debe cambiarse.

```agentica
def main() -> Void
  key = OpenSSL.Digest.hexdecode("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308").unwrap!
  iv = OpenSSL.Digest.hexdecode("cafebabefacedbaddecaf888").unwrap!
  header = "record 7".bytes
  sealed = OpenSSL.Cipher.aes_256_gcm_encrypt(key, iv, "attack at dawn".bytes, header).unwrap!
  puts(sealed.size)
  puts(OpenSSL.Digest.hexencode(sealed))
  opened = OpenSSL.Cipher.aes_256_gcm_decrypt(key, iv, sealed, header).unwrap!
  puts(String.from_bytes(opened).unwrap!)
  puts(OpenSSL.Cipher.aes_256_gcm_decrypt(key, iv, sealed, "record 8".bytes).ok?)
  puts(OpenSSL.Cipher.aes_256_gcm_decrypt(key, iv, sealed).ok?)
end
```

```output
30
ea6887b402b95b8325065a07f21f0e754294b29d6398414d4a28a9fb3317
attack at dawn
false
false
```

- La clave tiene 32 bytes; genérala con [`OpenSSL.Random.random_bytes(32)`](#random) o derívala con [`OpenSSL.KDF`](#password-hashing).
- El IV (el nonce) tiene 12 bytes y nunca debe usarse dos veces con la misma clave: dos mensajes con una clave y un IV iguales filtran el XOR de sus textos en claro y permiten a cualquiera falsificar etiquetas. Genera uno nuevo para cada mensaje con `OpenSSL.Random.random_bytes(12)` y envíalo junto a los bytes cifrados; no tiene que ser secreto.
- Una clave o un IV de otro tamaño, bytes cifrados más cortos que la etiqueta, o más de 2^36 - 32 bytes para cifrar dan un `error`, antes de cualquier trabajo.
- El tiempo crece con los datos y con `auth_data`, y no necesitan etiqueta de efecto.

## Hash de contraseñas {#password-hashing}

```signature
OpenSSL.KDF.pbkdf2_hmac_sha256(password: Bytes, salt: Bytes, iterations: Int, length: Int) -> Result[Bytes]
OpenSSL.KDF.scrypt(password: Bytes, salt: Bytes, n: Int, r: Int, p: Int, length: Int) -> Result[Bytes]
```

Un hash de contraseña es lento a propósito, para que adivinar contraseñas a partir de un hash robado también sea lento. `OpenSSL.KDF.pbkdf2_hmac_sha256` da `length` bytes de PBKDF2 (RFC 8018) con HMAC-SHA256, como hace `OpenSSL::KDF.pbkdf2_hmac` de Ruby con `hash: "SHA256"`; su costo es `iterations`. `OpenSSL.KDF.scrypt` da `length` bytes de scrypt (RFC 7914), como hace `OpenSSL::KDF.scrypt` de Ruby, que además necesita memoria: `n` es el costo, una potencia de 2, `r` el tamaño de bloque y `p` la paralelización. Guarda la sal (16 bytes aleatorios por contraseña) y los parámetros junto al hash, vuelve a derivar a partir de la contraseña dada y compara con [`OpenSSL.HMAC.secure_compare`](#checking-a-mac). Las mismas llamadas derivan una clave de cifrado a partir de una frase de contraseña.

```agentica
def main() -> Void
  salt = OpenSSL.Digest.hexdecode("8d2f1e0a9c6b5a4f3e2d1c0b9a8f7e6d").unwrap!
  stored = OpenSSL.KDF.pbkdf2_hmac_sha256("correct horse".bytes, salt, 600000, 32).unwrap!
  puts(OpenSSL.Digest.hexencode(stored))
  attempt = OpenSSL.KDF.pbkdf2_hmac_sha256("correct horse".bytes, salt, 600000, 32).unwrap!
  puts(OpenSSL.HMAC.secure_compare(attempt, stored))
  wrong = OpenSSL.KDF.pbkdf2_hmac_sha256("Correct horse".bytes, salt, 600000, 32).unwrap!
  puts(OpenSSL.HMAC.secure_compare(wrong, stored))
  key = OpenSSL.KDF.scrypt("correct horse".bytes, salt, 16384, 8, 1, 32).unwrap!
  puts(OpenSSL.Digest.hexencode(key))
  puts(OpenSSL.KDF.pbkdf2_hmac_sha256("pw".bytes, salt, 0, 32).ok?)
end
```

```output
685d9f0664089a1dceb6bfec27db35482562804c30a3669a9224cea9240f6609
true
false
8840f2f4d9d646327d081885af746152d33cef9cb0e22384713790a75b136ce2
false
```

- `iterations` es al menos 1 y `length` va de 1 a 1048576; la contraseña y la sal tienen como máximo 1048576 bytes cada una.
- El `n` de scrypt es mayor que 1 y menor que 2^(16 * r), `r` y `p` son al menos 1 con `r * p` menor que 2^30, y la memoria, 128 * r * (n + p + 2) bytes, es como máximo 1025 MiB. Esa memoria es nativa, fuera del recolector de basura, así que cada llamada puede ocupar hasta cerca de 1 GiB mientras se ejecuta. Con `n = 16384` y `r = 8` ocupa unos 16 MiB.
- Cualquier otro valor da un `error`, antes de cualquier trabajo.
- Con [`--max-heap`](/cli/#options), la memoria de una llamada cuenta desde que se hace hasta que termina, junto con el heap y las llamadas de otras tareas, también las que esperan un hilo. Una llamada que no cabe da un error de clase `crypto.failed` y no ocupa nada; su mensaje dice si ella sola supera el límite o si solo no cabe ahora. El heap aún puede crecer mientras una llamada se ejecuta. Un `JSON.parse` que no cabe junto a una llamada en curso termina la ejecución. En un servidor, limita cuántas contraseñas se procesan a la vez.
- La hoja de referencia rápida de OWASP sobre almacenamiento de contraseñas recomienda 600000 iteraciones para PBKDF2-HMAC-SHA256, y scrypt con `n = 131072`, `r = 8` y `p = 1`.
- Una llamada se ejecuta en el grupo de hilos de cómputo (los hilos de las llamadas nativas de `compute def`): la tarea espera, y las demás tareas siguen ejecutándose. La llamada de una tarea cancelada se omite si aún no ha empezado; una vez empezada, llega hasta su final y su clave se descarta. Dentro de un callback de código nativo, una llamada es `RUNTIME-NATIVE-CALLBACK`, porque ese callback no puede esperar. Una llamada iniciada no se puede detener, ni con `--max-steps` ni con una señal, y ocupa un hilo del grupo de cómputo hasta que termina. Por eso el trabajo tiene un límite, y una llamada válida tarda decenas de segundos como mucho: `iterations * ceil(length / 32)` es como máximo 50000000 para PBKDF2, y `r * p * (n + 16)` como máximo 2^25 (33554432) para scrypt, unas 80 y 32 veces las cifras de OWASP de arriba.
- No necesitan etiqueta de efecto.

## Triple DES y CMAC {#triple-des-and-cmac}

```signature
OpenSSL.Cipher.des_ede3_cbc_encrypt(key: Bytes, iv: Bytes, data: Bytes) -> Result[Bytes]
OpenSSL.Cipher.des_ede3_cbc_decrypt(key: Bytes, iv: Bytes, data: Bytes) -> Result[Bytes]
OpenSSL.CMAC.aes(key: Bytes, data: Bytes) -> Result[Bytes]
OpenSSL.CMAC.des_ede3(key: Bytes, data: Bytes) -> Result[Bytes]
```

Los mensajes de pago usan Triple DES y CMAC: bloques PIN, valores de comprobación de clave y los MAC de los mensajes ISO 8583. Estos integrados son para esos formatos, no para diseños nuevos; Triple DES CBC no está autenticado, y sus bloques de 8 bytes son pequeños. Solo dan lo que da OpenSSL: los formatos de mensaje, BCD y los algoritmos de MAC ISO 9797-1 pertenecen a un paquete.

`OpenSSL.Cipher.des_ede3_cbc_encrypt` cifra `data` con Triple DES en modo CBC y sin relleno, como hace `OpenSSL::Cipher.new("des-ede3-cbc")` de Ruby con `padding = 0`, y `OpenSSL.Cipher.des_ede3_cbc_decrypt` lo descifra. La clave tiene 24 bytes, o 16 para una clave de dos claves (K1 K2, que funciona como K1 K2 K1); el IV tiene 8 bytes; los datos son bloques completos de 8 bytes, y el resultado tiene el mismo tamaño. Rellena los datos como indique tu formato antes de cifrarlos.

```agentica
def main() -> Void
  key = OpenSSL.Digest.hexdecode("0123456789abcdeffedcba9876543210").unwrap!
  iv = Bytes.from_list(List.repeat(0, 8)).unwrap!
  sealed = OpenSSL.Cipher.des_ede3_cbc_encrypt(key, iv, "PIN 1234".bytes).unwrap!
  puts(OpenSSL.Digest.hexencode(sealed))
  opened = OpenSSL.Cipher.des_ede3_cbc_decrypt(key, iv, sealed).unwrap!
  puts(String.from_bytes(opened).unwrap!)
  check_value = OpenSSL.Cipher.des_ede3_cbc_encrypt(key, iv, iv).unwrap!.take(3)
  puts(OpenSSL.Digest.hexencode(check_value))
  puts(OpenSSL.Cipher.des_ede3_cbc_encrypt(key, iv, "PIN".bytes).ok?)
end
```

```output
1a3be5be6098e0d3
PIN 1234
08d7b4
false
```

`OpenSSL.CMAC.aes` da el CMAC (NIST SP 800-38B, RFC 4493) de `data` con AES: la clave tiene 16, 24 o 32 bytes, para AES-128, AES-192 o AES-256, y la etiqueta tiene 16 bytes. `OpenSSL.CMAC.des_ede3` lo da con Triple DES, con una clave de 24 o 16 bytes, y la etiqueta tiene 8 bytes. Ambas dan la etiqueta completa; cuando un formato envía un MAC más corto, toma sus primeros bytes y compruébalo con [`OpenSSL.HMAC.secure_compare`](#checking-a-mac).

```agentica
def main() -> Void
  key = OpenSSL.Digest.hexdecode("2b7e151628aed2a6abf7158809cf4f3c").unwrap!
  message = "0200 payment message".bytes
  tag = OpenSSL.CMAC.aes(key, message).unwrap!
  puts(OpenSSL.Digest.hexencode(tag))
  mac = tag.take(8)
  puts(OpenSSL.HMAC.secure_compare(OpenSSL.CMAC.aes(key, message).unwrap!.take(8), mac))
  tdes_key = OpenSSL.Digest.hexdecode("0123456789abcdeffedcba9876543210").unwrap!
  puts(OpenSSL.CMAC.des_ede3(tdes_key, message).unwrap!.size)
  puts(OpenSSL.CMAC.aes(key.take(10), message).ok?)
end
```

```output
384be8227f8ea73df2a5fe3da6056b99
true
8
false
```

- Una clave, un IV o datos de otro tamaño dan un `error`, antes de cualquier trabajo: nunca hay salida parcial.
- El tiempo crece con los datos, y no necesitan etiqueta de efecto.

## RSA-OAEP {#rsa-oaep}

```signature
OpenSSL.RSA.public_encrypt_oaep(pem: String, data: Bytes) -> Result[Bytes]
```

`OpenSSL.RSA.public_encrypt_oaep` cifra `data` con la clave pública RSA de `pem` y relleno OAEP con SHA-1 y MGF1-SHA-1, como hace `OpenSSL::PKey::RSA.new(pem).public_encrypt(data, OpenSSL::PKey::RSA::PKCS1_OAEP_PADDING)` de Ruby. Solo el propietario de la clave privada puede descifrar el resultado. Los `caching_sha2_password` y `sha256_password` de MySQL lo usan para enviar una contraseña al servidor sin TLS. `pem` guarda la clave como `-----BEGIN PUBLIC KEY-----` (SubjectPublicKeyInfo, lo que escribe `openssl pkey -pubout`) o como `-----BEGIN RSA PUBLIC KEY-----` (PKCS#1); solo se lee su primer bloque PEM. El resultado tiene el tamaño de la clave, 256 bytes para una clave de 2048 bits, y cambia en cada llamada, ya que OAEP genera una semilla aleatoria cada vez.

```agentica
PEM = (
  "-----BEGIN PUBLIC KEY-----\n" +
  "MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAs1ZCN9Wxre/bu7dwEeju\n" +
  "bBLygVJkUck+jMQuh8glJPrdzdDsmANl87e/f2/AC2+hmGVaXDCQhORyMBqRT0NW\n" +
  "NhdqwGviyW+lp3h6494ioX3HPTXyoauDWT4Ur2CKaetLO0iH/54vGQGyKGsKxCdD\n" +
  "kGV6hiftn3LKzq3rQ2k4lPEbam2V4SppaSG/d7iR/l4qVzKbPbIa3QqK75JI+PbI\n" +
  "rj5O9zKgeWS1VCVLMjp5GmUH3blNqbMo4bqm8uEBwD0R4/XgksAyV/xwDn/YUGm5\n" +
  "Ge3bi1fuS5ec3N0d6Nym9ueD1PV/s8luy+YYpBxw6d1o5fN/rA+crcKQf4xyquRS\n" +
  "kQIDAQAB\n" +
  "-----END PUBLIC KEY-----\n"
)

def main() -> Void
  sealed = OpenSSL.RSA.public_encrypt_oaep(PEM, "secret password".bytes).unwrap!
  puts(sealed.size)
  puts(sealed == OpenSSL.RSA.public_encrypt_oaep(PEM, "secret password".bytes).unwrap!)
  puts(OpenSSL.RSA.public_encrypt_oaep(PEM, OpenSSL.Random.random_bytes(215)).ok?)
  puts(OpenSSL.RSA.public_encrypt_oaep("not a key", "x".bytes).ok?)
end
```

```output
256
false
false
false
```

- `data` tiene como máximo el tamaño de la clave menos 42 bytes: 214 para una clave de 2048 bits, 470 para una de 4096 bits. Para enviar más, cífralo con [AES-256-GCM](#aes-256-gcm) con una clave aleatoria y cifra esa clave con RSA.
- Un `pem` sin clave pública PEM (se incluye una clave privada o un certificado), de más de 65536 bytes, una clave que no es RSA (EC o RSA-PSS), datos demasiado largos para la clave, o una clave que no puede cifrar (42 bytes o menos, más de 16384 bits, un módulo par, o un exponente par, igual a 1 o de más de 64 bits) da un `error`. Un fallo dentro de OpenSSL, como no tener bytes aleatorios para la semilla, detiene el programa con `RUNTIME-INTERNAL`.
- Solo cifra: no hay claves privadas, otros rellenos ni generación de claves. Las firmas RSA y la generación de claves están en [`OpenSSL.PKey`](#rsa-signatures).
- El trabajo es una sola operación de clave pública, acotada por esos límites, y necesita la etiqueta de efecto `random`, como `OpenSSL.Random`, así que una constante de módulo no puede llamarla.

## Claves opacas y Ed25519 {#key-handles-and-ed25519}

```signature
OpenSSL.PKey.generate_key(algorithm: String, bits: Int = 2048) -> Result[OpenSSL.PKey]
OpenSSL.PKey.new_raw_private_key(algorithm: String, key: Bytes) -> Result[OpenSSL.PKey]
OpenSSL.PKey.new_raw_public_key(algorithm: String, key: Bytes) -> Result[OpenSSL.PKey]
OpenSSL.PKey.read(pem: String) -> Result[OpenSSL.PKey]
key.public_key() -> OpenSSL.PKey
key.raw_private_key() -> Result[Bytes]
key.raw_public_key() -> Result[Bytes]
key.private_to_pem() -> Result[String]
key.public_to_pem() -> Result[String]
key.algorithm() -> String
key.private?() -> Bool
key.sign(data: Bytes, digest: String = "SHA256") -> Bytes
key.verify(signature: Bytes, data: Bytes, digest: String = "SHA256") -> Bool
```

`OpenSSL.PKey` es un handle opaco de una clave asimétrica (par de claves o clave pública) gestionada por OpenSSL, como `OpenSSL::PKey` de Ruby. Los constructores quedan en `OpenSSL.PKey`, y las operaciones sobre una clave son métodos del handle (`key.public_key`, `key.sign(data)`). Cada handle conoce su algoritmo y si contiene material privado, y `IO.inspect` solo muestra `<OpenSSL.PKey Ed25519 private>` o `<OpenSSL.PKey Ed25519 public>`, nunca bytes secretos.

```agentica
def main() -> Void
  seed = OpenSSL.Digest.hexdecode("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60").unwrap!
  priv = OpenSSL.PKey.new_raw_private_key("Ed25519", seed).unwrap!
  pub = priv.public_key
  _ = IO.inspect(priv)
  _ = IO.inspect(pub)
  puts("#{pub.algorithm} priv=#{priv.private?} pub=#{pub.private?}")
  sig = priv.sign("hello".bytes)
  puts(sig.size)
  puts(pub.verify(sig, "hello".bytes))
  puts(pub.verify(sig, "world".bytes))
end
```

```output
<OpenSSL.PKey Ed25519 private>
<OpenSSL.PKey Ed25519 public>
Ed25519 priv=true pub=false
64
true
false
```

- `OpenSSL.PKey.generate_key("Ed25519")` genera un nuevo par de claves con OpenSSL y lleva la etiqueta de efecto `random`, igual que `key.sign`; `"prime256v1"` crea una [clave EC](#ecdsa-p-256), `"RSA"` una [clave RSA](#rsa-signatures), `"X25519"` una [clave de acuerdo](#key-agreement-x25519-and-ecdh), y los demás nombres de algoritmo dan un error `crypto.key`. `bits` es el tamaño de una clave RSA; otro algoritmo solo acepta su valor por defecto, y cualquier otro `bits` da un error `crypto.key`.
- `OpenSSL.PKey.new_raw_private_key` y `OpenSSL.PKey.new_raw_public_key` reciben `"Ed25519"` o `"X25519"` y claves crudas de 32 bytes; otro algoritmo o longitud da un error `crypto.key`. `key.raw_private_key` falla en una clave solo pública o en un tipo sin forma cruda.
- `OpenSSL.PKey.read` lee un PEM privado PKCS#8 sin cifrar (`BEGIN PRIVATE KEY`) o un PEM público SubjectPublicKeyInfo (`BEGIN PUBLIC KEY`); los PEM cifrados o mal formados dan un error `crypto.key`, y un PEM de más de 65536 bytes da un error `crypto.key`. `key.private_to_pem` y `key.public_to_pem` exportan esos mismos formatos PEM.
- `key.sign(data)` devuelve una firma Ed25519 determinista de 64 bytes; `key.verify(signature, data)` devuelve `true` para una firma válida de 64 bytes y `false` en caso contrario. Ed25519 calcula el hash de los datos por sí mismo, así que donde `OpenSSL::PKey::PKey#sign` y `verify` de Ruby reciben un resumen criptográfico `nil`, una clave Ed25519 solo acepta el `digest` por defecto (omítelo), y cualquier otro detiene el programa con `RUNTIME-CRYPTO-DIGEST` en ese argumento. `key.public_key` descarta el material privado como hacen `RSA#public_key` y `EC#public_key` de Ruby, y `key.algorithm` devuelve `"Ed25519"`, `"X25519"`, `"EC"` o `"RSA"`. `key.sign` lleva la etiqueta de efecto `random` para todos los tipos de clave, Ed25519 incluido: un solo integrado firma con todas las claves, y ECDSA genera un nonce.
- Llamar a `key.verify` con un handle X25519, a `key.sign` con un handle solo público o X25519, o a `key.sign_pss` y `key.verify_pss` con un handle que no es RSA detiene el programa con `RUNTIME-CRYPTO-KEY-TYPE`.
- `OpenSSL.PKey` no tiene igualdad (`==`), `to_s` ni codificación JSON.

```agentica {expect="RUNTIME-CRYPTO-KEY-TYPE"}
def main() -> Void
  key = OpenSSL.PKey.generate_key("Ed25519").unwrap!
  puts(key.verify_pss("signature".bytes, "hello".bytes))
end
```

## ECDSA P-256 {#ecdsa-p-256}

```signature
OpenSSL.PKey.generate_key(algorithm: String, bits: Int = 2048) -> Result[OpenSSL.PKey]
key.sign(data: Bytes, digest: String = "SHA256") -> Bytes
key.verify(signature: Bytes, data: Bytes, digest: String = "SHA256") -> Bool
```

Una clave EC sobre la curva P-256 (`prime256v1`, el nombre que usa `OpenSSL::PKey::EC.generate("prime256v1")` de Ruby) firma con ECDSA y SHA-256, el `ES256` de JSON Web Signatures. Es un `OpenSSL.PKey` como una clave Ed25519: `key.algorithm` es `"EC"`, y `OpenSSL.PKey.read`, `key.public_key`, `key.private_to_pem` y `key.public_to_pem` la leen y escriben como PEM PKCS#8 y SubjectPublicKeyInfo.

```agentica
def main() -> Void
  priv = OpenSSL.PKey.generate_key("prime256v1").unwrap!
  pub = OpenSSL.PKey.read(priv.public_to_pem.unwrap!).unwrap!
  _ = IO.inspect(pub)
  sig = priv.sign("hello".bytes)
  puts(sig[0] == 0x30)
  puts(pub.verify(sig, "hello".bytes))
  puts(pub.verify(sig, "world".bytes))
  puts(priv.sign("hello".bytes) == sig)
end
```

```output
<OpenSSL.PKey EC public>
true
true
false
false
```

- `key.sign(data)` calcula el SHA-256 de `data` y devuelve la firma en DER, una secuencia ASN.1 de `r` y `s` de 70 a 72 bytes (rara vez menos), como hacen `key.sign("SHA256", data)` de Ruby y `openssl dgst -sha256 -sign`. La clave elige el hash: `digest` solo acepta `"SHA256"`, su valor por defecto, y otro resumen criptográfico detiene el programa con `RUNTIME-CRYPTO-DIGEST` en ese argumento. Cada firma usa un nonce aleatorio nuevo de OpenSSL, así que dos firmas de los mismos datos son distintas y las dos se verifican. La firma `(r, n - s)` de una firma válida `(r, s)` también se verifica (S alto y bajo), así que las firmas son maleables: nunca uses los bytes de una firma como identificador.
- `key.verify(signature, data)` devuelve `true` para una firma DER válida y `false` para cualquier otro contenido, incluida la forma cruda `r || s` de 64 bytes de JWS: [`key.verify_jws`](#jwk-and-jws) comprueba esa forma.
- `OpenSSL.PKey.generate_key` también acepta el nombre NIST `"P-256"`. Un PEM EC de otra curva (P-384, secp256k1) da un error `crypto.key`, igual que una clave que no pasa la comprobación de OpenSSL: un punto fuera de la curva, un escalar privado 0, o una clave privada cuyo punto público no corresponde. Una clave P-256 escrita con parámetros de curva explícitos se lee como P-256.
- Una clave EC no tiene forma cruda: `OpenSSL.PKey.new_raw_private_key`, `new_raw_public_key`, `key.raw_private_key` y `key.raw_public_key` dan un error `crypto.key` con ella.

## Firmas RSA {#rsa-signatures}

```signature
OpenSSL.PKey.generate_key(algorithm: String, bits: Int = 2048) -> Result[OpenSSL.PKey]
key.sign(data: Bytes, digest: String = "SHA256") -> Bytes
key.verify(signature: Bytes, data: Bytes, digest: String = "SHA256") -> Bool
key.sign_pss(data: Bytes, digest: String = "SHA256") -> Bytes
key.verify_pss(signature: Bytes, data: Bytes, digest: String = "SHA256") -> Bool
```

Una clave RSA firma con RSASSA-PKCS1-v1_5 (`key.sign`, los `RS256`, `RS384` y `RS512` de JSON Web Signatures) o con RSASSA-PSS (`key.sign_pss`, `PS256`, `PS384` y `PS512`), con el resumen criptográfico `"SHA256"`, `"SHA384"` o `"SHA512"`, como hacen `key.sign(digest, data)` y `key.sign_pss(digest, data, salt_length: :digest, mgf1_hash: digest)` de Ruby. Es un `OpenSSL.PKey` como los demás: `key.algorithm` es `"RSA"`, y `OpenSSL.PKey.read`, `key.public_key`, `key.private_to_pem` y `key.public_to_pem` la leen y escriben como PEM PKCS#8 y SubjectPublicKeyInfo; `read` también acepta las formas PKCS#1 (`BEGIN RSA PRIVATE KEY`, `BEGIN RSA PUBLIC KEY`).

```agentica
def main() -> Void
  priv = OpenSSL.PKey.generate_key("RSA", bits: 2048).unwrap!
  pub = OpenSSL.PKey.read(priv.public_to_pem.unwrap!).unwrap!
  _ = IO.inspect(pub)
  data = "hello".bytes
  rs256 = priv.sign(data)
  puts(rs256.size)
  puts(pub.verify(rs256, data))
  ps512 = priv.sign_pss(data, digest: "SHA512")
  puts(pub.verify_pss(ps512, data, digest: "SHA512"))
  puts(pub.verify_pss(ps512, data))
  puts(priv.sign_pss(data, digest: "SHA512") == ps512)
end
```

```output
<OpenSSL.PKey RSA public>
256
true
true
false
false
```

- Una firma es tan larga como el módulo de la clave: 256 bytes para una clave de 2048 bits. `key.sign` es determinista: la misma clave, el mismo resumen criptográfico y los mismos datos dan los mismos bytes. `key.sign_pss` usa una sal aleatoria, así que dos firmas de los mismos datos son distintas y las dos se verifican.
- PSS usa MGF1 con el mismo resumen criptográfico y una sal tan larga como el resumen (32, 48 o 64 bytes). Es la sal que exigen las JSON Web Signatures (RFC 7518 §3.5) y la que esperan la mayoría de los verificadores; el valor por defecto de OpenSSL al firmar es la sal más larga que admite la clave, que no es la forma de JWS. `key.verify_pss` solo acepta esa longitud de sal, así que una firma PSS hecha con otra sal (`salt_length: :max` de Ruby, por ejemplo) da `false`.
- `key.verify` y `key.verify_pss` devuelven `false` para una firma del otro relleno o de otro resumen criptográfico, y para bytes que no son una firma de la clave.
- El nombre de un resumen criptográfico es `"SHA256"`, `"SHA384"` o `"SHA512"`, en mayúsculas o minúsculas; otro (`"SHA1"`, `"SHA-256"`) detiene el programa con `RUNTIME-CRYPTO-DIGEST` en ese argumento.
- `OpenSSL.PKey.generate_key("RSA", bits: n)` crea una clave de 2048 a 16384 bits con el exponente 65537; otros tamaños dan un error `crypto.key`. La clave se crea en el grupo de hilos de cómputo, así que la tarea espera y las demás tareas siguen ejecutándose; una clave más grande tarda mucho más en crearse (una clave de 16384 bits puede tardar minutos), y una tarea cancelada descarta su clave. Firmar no: `key.sign` y `key.sign_pss` son una sola operación de clave privada en el planificador, que una clave grande ocupa un rato (decenas de milisegundos para una clave de 8192 bits).
- `OpenSSL.PKey.read` rechaza una clave RSA de menos de 2048 bits o de más de 16384 bits con un error `crypto.key`, también una clave pública que solo verificaría: una clave de menos de 2048 bits es demasiado débil para confiar en una firma suya (RFC 7518 §3.3 exige 2048 bits para `RS256`), y 16384 bits es el límite de OpenSSL. Una clave del tipo RSA-PSS (`id-RSASSA-PSS`, limitada a PSS) también da un error `crypto.key`, y también una clave privada cuyos números no son una clave de dos primos: un factor `p` o `q` de 0 o 1, factores cuyo producto no es `n` (una clave de tres primos), o `d`, `dp`, `dq` y `qi` que no corresponden con ellos ni con `e`. Un `n` par o un `e` par, 1 o de más de 64 bits también da un error `crypto.key`.

## Acuerdo de claves: X25519 y ECDH {#key-agreement-x25519-and-ecdh}

```signature
key.derive(peer_key: OpenSSL.PKey) -> Result[Bytes]
```

`key.derive(peer_key)` da el secreto compartido de una clave privada y la clave pública del otro lado, como hace `OpenSSL::PKey::PKey#derive` de Ruby: X25519 (RFC 7748), o ECDH entre dos claves EC en P-256. Cada lado deriva con su propia clave privada y la clave pública del otro, y los dos obtienen los mismos 32 bytes. Una clave X25519 viene de `OpenSSL.PKey.generate_key("X25519")`, de `OpenSSL.PKey.new_raw_private_key("X25519", bytes)` y `new_raw_public_key` (32 bytes cada una), o de un PEM con `OpenSSL.PKey.read`; `key.algorithm` es `"X25519"`.

```agentica
def main() -> Void
  alice = OpenSSL.PKey.generate_key("X25519").unwrap!
  bob = OpenSSL.PKey.generate_key("X25519").unwrap!
  bob_public = OpenSSL.PKey.new_raw_public_key("X25519", bob.raw_public_key.unwrap!).unwrap!
  _ = IO.inspect(bob_public)
  secret = alice.derive(bob_public).unwrap!
  puts(secret.size)
  puts(secret == bob.derive(alice.public_key).unwrap!)
  low = OpenSSL.PKey.new_raw_public_key("X25519", Bytes.from_list(List.repeat(0, 32)).unwrap!).unwrap!
  case alice.derive(low)
    ok(_) -> puts("agreed")
    error(e) -> puts(e.kind)
  end
end
```

```output
<OpenSSL.PKey X25519 public>
32
true
crypto.key
```

- El secreto es material de clave en crudo, no una clave: pásalo por una función de derivación de claves, como HKDF (RFC 5869) escrita con `OpenSSL.HMAC.sha256`, antes de usarlo como clave de cifrado. Un secreto ECDH es la coordenada x del punto compartido, como lo da Ruby.
- Una clave del otro lado de orden pequeño da un secreto X25519 todo a ceros, que `derive` rechaza con un error `crypto.key`, como recomienda RFC 7748 §6.1: la clave del otro lado llega de la red, así que el error es un `Result`, no una parada.
- La clave debe ser una clave privada X25519 o EC, y la del otro lado una clave del mismo tipo; si la del otro lado tiene clave privada, no se lee. Otra clave detiene el programa con `RUNTIME-CRYPTO-KEY-TYPE` en ese argumento. Todo handle EC está en P-256 (`OpenSSL.PKey.read` rechaza otras curvas), así que dos claves EC siempre coinciden en la curva.
- `derive` es una sola operación rápida en el planificador, como `key.sign`.

```agentica {expect="RUNTIME-CRYPTO-KEY-TYPE"}
def main() -> Void
  x = OpenSSL.PKey.generate_key("X25519").unwrap!
  ec = OpenSSL.PKey.generate_key("prime256v1").unwrap!
  puts(x.derive(ec.public_key).ok?)
end
```

## JWK y JWS {#jwk-and-jws}

```signature
OpenSSL.PKey.from_jwk(jwk: JSON.Value) -> Result[OpenSSL.PKey]
key.public_to_jwk() -> Result[JSON.Value]
key.private_to_jwk() -> Result[JSON.Value]
key.sign_jws(data: Bytes) -> Bytes
key.verify_jws(signature: Bytes, data: Bytes) -> Bool
```

`OpenSSL.PKey.from_jwk(jwk)` lee una JSON Web Key (RFC 7517), un objeto JSON como una clave de `"keys"` de un JWK Set, y `key.public_to_jwk` y `key.private_to_jwk` escriben una: una clave Ed25519 o X25519 (`"kty": "OKP"`, RFC 8037), una clave EC en P-256 (`"kty": "EC"`, `"crv": "P-256"`) o una clave RSA (`"kty": "RSA"`), con los números de RFC 7518 §6 en base64url. Una JWK con `"d"` es una clave privada. `key.sign_jws(data)` firma con una clave EC en la forma cruda `r || s` que usa JWS `ES256` (RFC 7518 §3.4), y `key.verify_jws(signature, data)` comprueba esa forma.

```agentica
def main() -> Void
  key = OpenSSL.PKey.generate_key("prime256v1").unwrap!
  jwk = key.public_to_jwk.unwrap!
  puts(JSON.encode(jwk.get("crv").unwrap!))
  peer = OpenSSL.PKey.from_jwk(jwk).unwrap!
  _ = IO.inspect(peer)
  sig = key.sign_jws("header.payload".bytes)
  puts(sig.size)
  puts(peer.verify_jws(sig, "header.payload".bytes))
  puts(peer.verify(key.sign("header.payload".bytes), "header.payload".bytes))
  ed = JSON.parse(
    "{\"kty\":\"OKP\",\"crv\":\"Ed25519\",\"alg\":\"ES256\",\"x\":\"11qYAYKxCrfVS_7TyWQHOg7hcvPapiMlrwIaaPcHURo\"}",
  )

  case OpenSSL.PKey.from_jwk(ed.unwrap!)
    ok(_) -> puts("imported")
    error(e) -> puts(e.kind)
  end
end
```

```output
"P-256"
<OpenSSL.PKey EC public>
64
true
true
crypto.key
```

- El tipo y el tamaño de una clave son parte de su handle, así que la JWK debe corresponder: `kty` y `crv` nombran una clave que el handle admite, y un miembro `alg`, si lo hay, es un algoritmo de esa clave: `"EdDSA"` o `"Ed25519"` para Ed25519, `"ES256"` o uno `"ECDH-ES"` para EC, uno `"ECDH-ES"` para X25519, y de `"RS256"` a `"PS512"`, `"RSA-OAEP"` o `"RSA-OAEP-256"` para RSA. Otra JWK da un error `crypto.key`: una clave simétrica `"oct"`, otra curva (P-384, X448), una clave `"RSA1_5"`, una clave RSA de varios primos (`"oth"`), o un miembro que falta, no es una cadena o no es base64url sin relleno.
- Los números deben formar una clave válida, o la JWK da un error `crypto.key`: un punto EC en la curva con `x`, `y` y `d` de 32 bytes cada uno, un `x` OKP de 32 bytes que es la clave pública de su `d`, y una clave RSA de 2048 a 16384 bits con un `n` impar y un `e` impar de 3 a 64 bits. Un número RSA con bytes cero al principio se acepta; los bits sobrantes del último carácter base64url deben ser cero. Una JWK RSA privada necesita `p`, `q`, `dp`, `dq` y `qi` además de `d`, y deben formar una clave de dos primos, como pide `OpenSSL.PKey.read`.
- Los demás miembros, como `kid`, `use` y `key_ops`, no se leen, y la JWK exportada solo tiene `kty`, `crv` (no para RSA) y los números, en el orden de RFC 7518: añádele tú un `kid`. Importar una JWK exportada devuelve la misma clave. `JSON.parse` se queda con el último valor de un miembro repetido, así que un texto JWK que da `"x"` dos veces se importa con el segundo.
- El miembro `alg` solo se comprueba al importar. El handle no guarda `alg`, `use` ni `key_ops`, así que la clave sirve para todas las operaciones de su tipo: una JWK `"ES256"` también deriva con ECDH, y una `"RS256"` también firma con PSS. Para limitar una clave a un algoritmo, comprueba tú su `alg` antes de usarla.
- `key.private_to_jwk` da un error `crypto.key` con una clave solo pública. Su JWK guarda la clave privada en texto en claro, como `key.private_to_pem`: no la pongas en los registros y nunca la envíes adonde va una JWK pública.
- `key.sign_jws` recibe una clave privada EC y `key.verify_jws` una clave EC; otra clave detiene el programa con `RUNTIME-CRYPTO-KEY-TYPE` en ese argumento. Una firma que no tiene 64 bytes, incluida la forma DER de `key.sign`, hace que `verify_jws` devuelva `false`. Una firma Ed25519 (`EdDSA`) y las RSA (`RS256`, `PS256`) tienen una sola forma, así que `key.sign` y `key.sign_pss` ya dan sus bytes de JWS.

## Números aleatorios {#random}

```signature
OpenSSL.Random.random_bytes(count: Int = 16) -> Bytes
OpenSSL.Random.hex(count: Int = 16) -> String
OpenSSL.Random.uuid() -> String
```

`OpenSSL.Random.random_bytes(count)` da un `Bytes` de `count` bytes del generador aleatorio seguro de OpenSSL (`RAND_bytes`), que el sistema siembra. `OpenSSL.Random.hex(count)` da `count` de esos bytes como `2 * count` dígitos hexadecimales en minúsculas. `OpenSSL.Random.uuid` da un UUID aleatorio versión 4 (RFC 9562): 36 caracteres en minúsculas, como `"2ddb7c9f-b237-4edc-b8ae-d3a42c7135f5"`. Sin argumento, `random_bytes` y `hex` generan 16 bytes, como en Ruby.

```agentica
def main() -> Void
  key = OpenSSL.Random.random_bytes(32)
  puts(key.size)
  puts(OpenSSL.Random.hex.size)
  id = OpenSSL.Random.uuid
  puts(id.size)
  puts(String.slice(id, 14, 1))
end
```

```output
32
32
36
4
```

Cada ejecución da otros valores.

- Usa `OpenSSL.Random` para claves, sales, tokens de sesión, enlaces para restablecer contraseñas e IDs que no deban poder adivinarse. [`Random`](/library/io-and-system/system/#randomint) está sembrado y `--seed` lo repite, así que no sirve para secretos.
- `count` debe ir de 0 a 1048576 (1 MiB); cualquier otro `count` detiene el programa con `RUNTIME-INVALID-COUNT` en el argumento. Una clave o un token necesita de 16 a 64 bytes.
- Si el sistema no puede dar bytes aleatorios, la llamada detiene el programa con `RUNTIME-INTERNAL`. Nunca da bytes débiles en su lugar.
- Las llamadas tienen la etiqueta de efecto `random`, así que una constante de módulo no puede llamarlas. El tiempo de `random_bytes` y `hex` crece con `count`.

```agentica {expect="RUNTIME-INVALID-COUNT"}
def main() -> Void
  puts(OpenSSL.Random.hex(-1))
end
```
