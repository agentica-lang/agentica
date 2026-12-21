# Bytes

`Bytes` is an immutable byte string: one byte for each item (a `List[Int]`
takes eight). Use it for data that is not text. An item reads as an `Int` in
`0..255`. `Bytes` is a reserved name (`CHECK-REDEFINED-NAME` for a struct, enum
or import alias).

There is no literal: write `"PK".bytes`,
`OpenSSL.Digest.hexdecode("504b0304").unwrap!` or
`Bytes.from_list([80, 75, 3, 4]).unwrap!`. `"text".bytes` on a literal without
interpolation is a constant made once at load, so it needs no module constant
to stay cheap in a loop.

```text
s.bytes -> Bytes                          # UTF-8 bytes of a String
Bytes.from_list(list: List[Int]) -> Result[Bytes]   # error names the first item outside 0..255
b.to_a -> List[Int]                       # the way to map, select, reduce: Bytes has none
b.length, b.size -> Int
b.empty? -> Bool
b.at(i), b[i] -> Int                      # halts outside the bytes (RUNTIME-INDEX-OUT-OF-RANGE)
b.slice(start, length) -> Bytes           # halts outside the bounds
b.index(byte, from = 0) -> Optional[Int]  # first index at or after from; from < 0 counts from the end
b.to_i(start, length) -> Result[Int]      # the decimal Int in a range, no copy; halts outside the bounds
b.take(n), b.drop(n) -> Bytes             # clamp to the length; n < 0 is RUNTIME-INVALID-COUNT
a + b -> Bytes
Bytes.concat(list: List[Bytes]) -> Bytes  # one copy
Bytes.build do |out| ... end -> Bytes     # out.write(v, ...): 1 to 8 values
b.each do |byte| ... end                  # Void
for byte in b ... end
b.decode(encoding) -> Result[String]      # text in an encoding; see below
b.scrub(replacement = "�") -> String      # UTF-8, each bad sequence replaced
b.incomplete_utf8_length -> Int           # 0..3 bytes at the end that cut a character; keep them for the next chunk
string.encode(encoding) -> Result[Bytes]
```

- `decode` and `encode` take `utf-8`, `utf-16`, `utf-16le`, `utf-16be`,
  `utf-32`, `utf-32le`, `utf-32be`, `ascii`, `latin-1`, `iso-8859-15` and
  `windows-1252`, without case and with `_` as `-` (common aliases such as
  `utf8`, `latin1`, `cp1252` work). Plain `utf-16` and `utf-32` read and drop a
  byte order mark (big-endian without one) and write one; the other forms keep a
  mark as U+FEFF. Errors are strict and end with `at byte N` (decode) or `at
  index N` (encode); an unknown name is an error too. A decode error, and the
  one of `String.from_bytes`, also has N in `details["byte"]`: the length of
  the valid start, so `b.slice(0, n)` decodes. For UTF-8, use `s.bytes`
  and `String.from_bytes`, or `b.scrub` for logs and process output that may
  hold bad bytes (one U+FFFD per bad sequence, as Python's `"replace"`).
  `latin-1` maps each byte to one character and back:
  `b.decode("latin-1").unwrap!` and `s.encode("latin-1")` round-trip any bytes
  (for example inside an `error(...)` text).

- `==` and `!=` compare length and bytes. They are not constant time: compare
  MACs and tokens with `OpenSSL.HMAC.secure_compare`. There is no `<`, and
  `b == "s"` is `CHECK-TYPE-MISMATCH`.
- Name a byte by its character, not its code:

  ```ruby
  DIGITS = "0".code.."9".code

  def digit?(b: Bytes, i: Int) -> Bool = DIGITS.include?(b[i])
  ```

- A `Bytes` is a `Map` key, an `ATS` key or a `Set` item.
- Not JSON: `JSON.encode(b)` is `CHECK-NOT-ENCODABLE`, and a `Bytes` field of a
  decode target is `CHECK-NOT-DECODABLE`. Write it as Base64 text first.
- `slice`, `take` and `drop` copy. `+` in a loop is quadratic. For many small
  parts (a wire reply) use `Bytes.build`: `out.write` appends a `Bytes` or
  `String` as is and any other value as its `to_s`, with no `String` for an
  `Int`. `out` works only inside the block, in its task; a write after the block
  or from another task is `RUNTIME-BUILDER-CLOSED`. To build bytes one at a
  time from `Int`s, build a `List[Int]` and call `Bytes.from_list` once.
- The `OpenSSL` family, `Base64`, `Zlib`, the `*_bytes` calls of `IO`,
  `File`, `TCP` and `Process`, and `std/binary` take and return `Bytes`. The
  `Native` array builtins use `List[Int]` or `List[Float]`, not bytes.
- `List.uniq`, `tally` and `group_by` take `Bytes` items or keys. `==`
  compares a `List[Bytes]` item by item.
