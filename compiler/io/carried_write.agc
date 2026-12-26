## Writes the file of `agentica build --exe`: a copy of the binary with the program at its end
## (bytecode/carried_file.agc). The binary is read in pieces, so it is never whole in memory.

import CarriedFile from "../bytecode/carried_file"
import RandomName from "random_name"
import SaveFile from "save_file"

## What the write did: the size of the file, a binary that cannot carry a program, or a file that cannot be written,
## with the reason.
enum Written
  Done(Int)
  BadBase(String)
  Failed(String)
end

## Writes the copy of the binary `base` with `payload` to `output`. The file is made beside `output` and renamed over
## it, so `output` is the old file or the whole new one, and a write that fails leaves nothing.
def write(base: String, output: String, payload: CarriedFile.Payload) -> Written
  opened = File.open(base, "read", TIMEOUT_MS)
  return Written.BadBase(opened.message) if !opened.ok?

  source = opened.unwrap!
  written = Written.Failed("")
  case find_slot(source)
    error(why) -> written = Written.BadBase(why.message)
    ok(found) -> written = place(source, found, output, payload)
  end

  _ = File.close(source, TIMEOUT_MS)
  written
end

private

TIMEOUT_MS = 60_000
# One File.read_bytes or File.write_bytes takes at most 1 MiB.
PIECE = 1_048_576
# rwxr-xr-x
EXECUTABLE = 493

# Where the slot of a binary of `size` bytes is.
struct Slot
  at: Int
  size: Int
end

def find_slot(source: File.Handle) -> Result[Slot]
  magic = CarriedFile.magic()
  found: List[Int] = []
  size = 0
  tail = "".bytes
  while true
    piece = try File.read_bytes(source, PIECE, TIMEOUT_MS)
    break if piece.empty?

    window = Bytes.concat([tail, piece])
    start = size - tail.size
    found = found.concat(CarriedFile.places(window, magic).map do |at: Int| start + at end)
    size += piece.size
    tail = window.drop((window.size - CarriedFile.MAGIC_SIZE + 1).clamp(0, window.size))
  end

  return error("it has no place for a program") if found.size != 1 or found[0] + CarriedFile.SLOT_SIZE > size

  at = found[0]
  try File.seek(source, at + CarriedFile.MAGIC_SIZE, TIMEOUT_MS)
  numbers = try read_exactly(source, CarriedFile.SLOT_SIZE - CarriedFile.MAGIC_SIZE)
  return error("it carries a program already") if numbers.to_a.any? do |byte: Int| byte != 0 end

  ok(Slot(at: at, size: size))
end

def read_exactly(source: File.Handle, size: Int) -> Result[Bytes]
  parts: List[Bytes] = []
  left = size
  while left > 0
    part = try File.read_bytes(source, left.clamp(0, PIECE), TIMEOUT_MS)
    return error("it changed while it was read") if part.empty?

    parts = parts.push(part)
    left -= part.size
  end

  ok(Bytes.concat(parts))
end

def place(source: File.Handle, slot: Slot, output: String, payload: CarriedFile.Payload) -> Written
  suffix = RandomName.hex()
  return Written.Failed(suffix.message) if !suffix.ok?

  fresh = "#{output}.new-#{suffix.unwrap!}"
  made = fill(source, slot, fresh, payload)
  if made.ok?
    placed = Path.replace(fresh, output, TIMEOUT_MS)
    return Written.Done(made.unwrap!) if placed.ok?

    made = error(placed.message)
  end

  _ = Path.remove(fresh, TIMEOUT_MS)
  Written.Failed(made.message)
end

# Makes the file at `path` and gives its size.
def fill(source: File.Handle, slot: Slot, path: String, payload: CarriedFile.Payload) -> Result[Int]
  out = try File.open(path, "write", TIMEOUT_MS)
  filled = copy(source, slot, out, payload)
  closed = File.close(out, TIMEOUT_MS)
  return filled if !filled.ok?

  try closed
  try File.chmod(path, EXECUTABLE, TIMEOUT_MS)
  filled
end

def copy(source: File.Handle, slot: Slot, out: File.Handle, payload: CarriedFile.Payload) -> Result[Int]
  padding = CarriedFile.padding(slot.size)
  offset = slot.size + padding.size
  after = slot.at + CarriedFile.SLOT_SIZE

  try copy_part(source, out, 0, slot.at + CarriedFile.MAGIC_SIZE)
  try File.write_bytes(out, try CarriedFile.numbers(offset, payload), TIMEOUT_MS)
  try copy_part(source, out, after, slot.size - after)
  try File.write_bytes(out, padding, TIMEOUT_MS)
  for piece in payload.pieces
    try SaveFile.write_all(out, piece, TIMEOUT_MS)
  end

  ok(offset + payload.length)
end

def copy_part(source: File.Handle, out: File.Handle, from: Int, size: Int) -> Result[Void]
  try File.seek(source, from, TIMEOUT_MS)
  left = size
  while left > 0
    part = try read_exactly(source, left.clamp(0, PIECE))
    try File.write_bytes(out, part, TIMEOUT_MS)
    left -= part.size
  end

  ok()
end
