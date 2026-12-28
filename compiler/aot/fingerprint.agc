## What ties the C of a program to its bytecode: the SHA-256 of the .agcb file without its sources and spans. So an
## edit of a comment changes nothing, and a new version of Agentica, whose translator may write other C, changes it.
## vm/agentica_aot.h says the same to the VM. The layout is docs/vm/18-bytecode-format.md §18.3.

def of(bytecode: Bytes) -> Bytes
  header = after_text(bytecode, 8)
  sources = u32(bytecode, header)
  at = header + 4
  for _ in 0...(sources * 2)
    at = after_text(bytecode, at)
  end

  tables = at + 4 + u32(bytecode, at) * SPAN_BYTES
  OpenSSL.Digest.sha256(Bytes.concat([bytecode.take(header), bytecode.drop(tables)]))
end

private

SPAN_BYTES = 20

def after_text(bytecode: Bytes, at: Int) -> Int = at + 4 + u32(bytecode, at)

def u32(bytecode: Bytes, at: Int) -> Int
  bytecode[at] + bytecode[at + 1] * 256 + bytecode[at + 2] * 65_536 + bytecode[at + 3] * 16_777_216
end
