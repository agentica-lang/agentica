## Writes the file of `agentica build --exe`: a copy of the binary with the program at its end
## (bytecode/carried_file.agc). The binary is read in pieces, so it is never whole in memory, except on macOS, where
## the signature needs all of it.

import CarriedFile from "../bytecode/carried_file"
import ExeMacho from "../bytecode/exe_macho"
import Paths from "../modules/import_path"
import RandomName from "random_name"
import SaveFile from "save_file"

## What the write did: the size of the file, a binary that cannot carry a program, one that is not the binary that
## compiled it, or a file that cannot be written, with the reason.
enum Written
  Done(Int)
  BadBase(String)
  Changed
  Failed(String)
end

## The size and time of the binary `base`, by which `write` sees that it is not the one that compiled the program.
def stamp(base: String) -> String
  case File.stat(base, TIMEOUT_MS)
    ok(found) -> "#{found.size_bytes} #{found.modified_seconds}"
    error(_) -> ""
  end
end

## Writes the copy of the binary `base`, whose stamp was `before`, with `payload` to `output`. The file is always a new
## one, made beside `output` and renamed over it: `output` is the old file or the whole new one, a write that fails
## leaves nothing, and the new file does not get the signature that macOS keeps for a file that ran. On `macos` the
## file is a signed one (bytecode/exe_macho.agc), with the last part of `output` as its name.
def write(base: String, before: String, output: String, payload: CarriedFile.Payload, macos: Bool) -> Written
  written = write_checked(base, before, output, payload, macos)
  case written
    Written.BadBase(_) -> return Written.Changed if stamp(base) != before
    _ -> written = written
  end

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

def write_checked(base: String, before: String, output: String, payload: CarriedFile.Payload, macos: Bool) -> Written
  opened = File.open(base, "read", TIMEOUT_MS)
  return Written.BadBase(opened.message) if !opened.ok?

  source = opened.unwrap!
  written = Written.Failed("")
  if macos
    written = write_signed(source, base, before, output, payload)
  else
    case find_slot(source)
      error(why) -> written = Written.BadBase(why.message)
      ok(found) -> written = place(base, before, output) do |path: String| fill(source, found, path, payload) end
    end
  end

  _ = File.close(source, TIMEOUT_MS)
  written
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

def write_signed(
  source: File.Handle,
  base: String,
  before: String,
  output: String,
  payload: CarriedFile.Payload,
) -> Written
  name = Paths.last_part(output)
  return Written.Failed("it has no file name") if name == ""

  binary = read_whole(source)
  return Written.BadBase(binary.message) if !binary.ok?

  case ExeMacho.carry(binary.unwrap!, payload, name)
    error(why) -> Written.BadBase(why.message)
    ok(pieces) -> place(base, before, output) do |path: String| fill_signed(path, pieces) end
  end
end

def read_whole(source: File.Handle) -> Result[Bytes]
  parts: List[Bytes] = []
  while true
    part = try File.read_bytes(source, PIECE, TIMEOUT_MS)
    break if part.empty?

    parts = parts.push(part)
  end

  ok(Bytes.concat(parts))
end

# Makes a new file with `make`, which gets its path, and renames it to `output`.
def place(base: String, before: String, output: String, make: Fn[String, Written]) -> Written
  suffix = RandomName.hex()
  return Written.Failed(suffix.message) if !suffix.ok?

  fresh = "#{output}.new-#{suffix.unwrap!}"
  made = make.call(fresh)
  case made
    Written.Done(_) ->
      if stamp(base) != before
        made = Written.Changed
      else
        placed = Path.replace(fresh, output, TIMEOUT_MS)
        return made if placed.ok?

        made = Written.Failed(placed.message)
      end

    _ -> made = made
  end

  _ = Path.remove(fresh, TIMEOUT_MS)
  made
end

def fill(source: File.Handle, slot: Slot, path: String, payload: CarriedFile.Payload) -> Written
  size = slot.size + CarriedFile.padding(slot.size).size + payload.length
  save(path, size) do |out: File.Handle| copy(source, slot, out, payload) end
end

def fill_signed(path: String, pieces: List[Bytes]) -> Written
  size = pieces.map { |piece: Bytes| piece.size }.sum
  save(path, size) do |out: File.Handle| write_pieces(out, pieces) end
end

# Makes the file at `path` of `size` bytes with `fill_in`, whose answer is the one of `copy`.
def save(path: String, size: Int, fill_in: Fn[File.Handle, Result[String]]) -> Written
  opened = File.open(path, "write", TIMEOUT_MS)
  return Written.Failed(opened.message) if !opened.ok?

  copied = fill_in.call(opened.unwrap!)
  closed = File.close(opened.unwrap!, TIMEOUT_MS)
  return Written.Failed(copied.message) if !copied.ok?
  return Written.BadBase(copied.unwrap!) if copied.unwrap! != ""
  return Written.Failed(closed.message) if !closed.ok?

  allowed = File.chmod(path, EXECUTABLE, TIMEOUT_MS)
  return Written.Failed(allowed.message) if !allowed.ok?

  Written.Done(size)
end

# Writes the whole file. An error is one of `out`; the text is why the binary could not be read, or "".
def copy(source: File.Handle, slot: Slot, out: File.Handle, payload: CarriedFile.Payload) -> Result[String]
  padding = CarriedFile.padding(slot.size)
  after = slot.at + CarriedFile.SLOT_SIZE

  unread = try copy_part(source, out, 0, slot.at + CarriedFile.MAGIC_SIZE)
  return ok(unread) if unread != ""

  try File.write_bytes(out, try CarriedFile.numbers(slot.size + padding.size, payload), TIMEOUT_MS)
  unread = try copy_part(source, out, after, slot.size - after)
  return ok(unread) if unread != ""

  try File.write_bytes(out, padding, TIMEOUT_MS)
  write_pieces(out, payload.pieces)
end

def write_pieces(out: File.Handle, pieces: List[Bytes]) -> Result[String]
  for piece in pieces
    try SaveFile.write_all(out, piece, TIMEOUT_MS)
  end

  ok("")
end

def copy_part(source: File.Handle, out: File.Handle, from: Int, size: Int) -> Result[String]
  found = File.seek(source, from, TIMEOUT_MS)
  return ok(found.message) if !found.ok?

  left = size
  while left > 0
    part = read_exactly(source, left.clamp(0, PIECE))
    return ok(part.message) if !part.ok?

    try File.write_bytes(out, part.unwrap!, TIMEOUT_MS)
    left -= part.unwrap!.size
  end

  ok("")
end
