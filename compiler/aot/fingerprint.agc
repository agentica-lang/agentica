## What ties the C of a program to its bytecode: the SHA-256 of all bytes of the .agcb file after the spans section.
## That is the constants, the builtins, the functions and the tables between them, so an edit of a comment changes
## nothing. vm/agentica_aot.h says the same to the VM. The layout is docs/vm/18-bytecode-format.md §18.3.

def of(bytecode: Bytes) -> Bytes
  at = after_text(bytecode, 8)
  sources = u32(bytecode, at)
  at += 4
  for _ in 0...(sources * 2)
    at = after_text(bytecode, at)
  end

  OpenSSL.Digest.sha256(bytecode.drop(at + 4 + u32(bytecode, at) * SPAN_BYTES))
end

private

SPAN_BYTES = 20

def after_text(bytecode: Bytes, at: Int) -> Int = at + 4 + u32(bytecode, at)

def u32(bytecode: Bytes, at: Int) -> Int
  bytecode[at] + bytecode[at + 1] * 256 + bytecode[at + 2] * 65_536 + bytecode[at + 3] * 16_777_216
end
