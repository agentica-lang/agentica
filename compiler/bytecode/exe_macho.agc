## The Mach-O file that carries a program: a copy of the `agentica` binary with the program at the end of __LINKEDIT,
## and a new ad-hoc signature behind it (#2436). The slot and the program are those of carried_file.agc. The signature
## covers the program: `codesign --strict` refuses bytes after a signature.
##
## The base is not trusted: a number of it is compared with the size of the file, or of its load command, before use.
## A base that breaks a rule of `read_layout` or `find_slot` is refused; the offsets in other commands are not checked.

import CarriedFile from "carried_file"
import Wire from "bytecode_bytes"

## The two pieces of the file: all that is signed, and the signature. `name` is the identifier of the signature. An
## error says why `base` cannot carry a program, or that `name` is empty or has a zero byte.
def carry(base: Bytes, payload: CarriedFile.Payload, name: String) -> Result[List[Bytes]]
  return error("the name of the program is not valid") if name == "" or name.bytes.to_a.include?(0)

  layout = try read_layout(base)
  slot = try find_slot(base, layout)
  room = CarriedFile.padding(layout.kept)
  offset = layout.kept + room.size
  tail = CarriedFile.padding(offset + payload.length)
  limit = offset + payload.length + tail.size
  size = signature_size(limit, name)
  size += CarriedFile.padding(size).size
  return error("the file would be larger than 4 GiB") if limit + size > MAX_U32

  used = limit + size - layout.linkedit.offset
  edits = [
    Edit(at: layout.linkedit.at + 32, bytes: Wire.i64(round_up(used, layout.memory_page))),
    Edit(at: layout.linkedit.at + 48, bytes: Wire.i64(used)),
    Edit(at: layout.signature, bytes: words([CODE_SIGNATURE, 16, limit, size])),
    Edit(at: layout.uuid + 8, bytes: build_uuid(base.slice(layout.uuid + 8, 16), payload)),
    Edit(at: slot + CarriedFile.MAGIC_SIZE, bytes: (try CarriedFile.numbers(offset, payload)).to_a),
  ]

  if !layout.signed
    edits = edits.push(Edit(at: 16, bytes: words([layout.count + 1, layout.commands_end - HEADER_SIZE + 16])))
  end

  signed = Bytes.concat((try changed(base, layout.kept, edits)).push(room).concat(payload.pieces).push(tail))
  ok([signed, try signature(signed, size, name, layout.text.size)])
end

private

MAGIC_64 = 0xFEEDFACF
EXECUTE = 2
ARM64 = 0x0100000C
X86_64 = 0x01000007
SYMTAB = 0x02
SEGMENT_64 = 0x19
UUID = 0x1B
CODE_SIGNATURE = 0x1D
HEADER_SIZE = 32
SEGMENT_SIZE = 72
SECTION_SIZE = 80
# The commands of the binary have about 2 KiB.
MAX_COMMANDS = 65_536
BAD_COMMANDS = "its load commands are not valid"
MAX_U32 = 0xFFFFFFFF

EMBEDDED_SIGNATURE = 0xFADE0CC0
# The same as a little-endian number.
SIGNATURE_START = 0xC00CDEFA
CODE_DIRECTORY = 0xFADE0C02
# The first version with the bounds of __TEXT.
DIRECTORY_VERSION = 0x20400
ADHOC = 2
MAIN_BINARY = 1
# The SuperBlob with one entry, and the CodeDirectory without the identifier and the hashes.
BLOB_SIZE = 20
DIRECTORY_SIZE = 88
HASH_SIZE = 32
SHA256 = 2
PAGE_BITS = 12
PAGE = 4096

# A segment: where its command is, its name with the zeros, the end of its memory, its place in the file, and the
# number of its sections.
struct Segment
  at: Int
  name: Bytes
  memory: Int
  memory_end: Int
  offset: Int
  size: Int
  sections: Int
end

# The load commands that the writer reads: the segments, the places of LC_UUID and LC_CODE_SIGNATURE, and the end
# of the string table.
struct Commands
  segments: List[Segment]
  uuids: List[Int]
  signatures: List[Int]
  strings_end: Int
end

# What the writer needs of a base. `signature` is the place of LC_CODE_SIGNATURE, a free one when not `signed`; `kept`
# is how much of the file stays: up to the old signature, or all.
struct Layout
  segments: List[Segment]
  text: Segment
  linkedit: Segment
  count: Int
  commands_end: Int
  uuid: Int
  signed: Bool
  signature: Int
  kept: Int
  memory_page: Int
end

# Bytes that replace as many of the base.
struct Edit
  at: Int
  bytes: List[Int]
end

def read_layout(base: Bytes) -> Result[Layout]
  if base.size < HEADER_SIZE or u32(base, 0) != MAGIC_64 or u32(base, 12) != EXECUTE
    return error("it is not a 64-bit Mach-O program")
  end

  cpu = u32(base, 4)
  return error("it is for another processor") if cpu != ARM64 and cpu != X86_64

  count = u32(base, 16)
  size = u32(base, 20)
  return error(BAD_COMMANDS) if size > MAX_COMMANDS or HEADER_SIZE + size > base.size or count > size / 8

  commands_end = HEADER_SIZE + size
  found = try read_commands(base, count, commands_end)
  # Each program needs a build UUID of its own, made from the one that the linker wrote.
  return error("it does not have one LC_UUID") if found.uuids.size != 1

  segments = found.segments
  text = try named(segments, "__TEXT")
  linkedit = try named(segments, "__LINKEDIT")
  return error("its __TEXT does not start the file") if text.offset != 0 or text.size < commands_end

  last = segments.all? do |segment: Segment| segment.at == linkedit.at or before?(segment, linkedit) end
  return error("__LINKEDIT is not its last segment") if !last
  return error("it was cut, or has bytes after its end") if linkedit.offset + linkedit.size != base.size

  signed = found.signatures.size == 1
  place = commands_end
  kept = base.size
  if signed
    place = found.signatures[0]
    kept = u32(base, place + 8)
    if kept < linkedit.offset or kept + u32(base, place + 12) != base.size
      return error("its signature is not at its end")
    end

    if kept + 4 > base.size or u32(base, kept) != SIGNATURE_START
      return error("its signature does not start where it says")
    end
  elsif !free?(base, text, commands_end)
    return error("it has no signature, and no room for one")
  end

  return error("its string table goes past its data") if found.strings_end > kept

  # The size of a page of memory, not of the pages that the signature covers.
  memory_page = 4096
  if cpu == ARM64
    memory_page = 16_384
  end

  ok(
    Layout(
      segments: segments,
      text: text,
      linkedit: linkedit,
      count: count,
      commands_end: commands_end,
      uuid: found.uuids[0],
      signed: signed,
      signature: place,
      kept: kept,
      memory_page: memory_page,
    ),
  )
end

def read_commands(base: Bytes, count: Int, commands_end: Int) -> Result[Commands]
  segments: List[Segment] = []
  uuids: List[Int] = []
  signatures: List[Int] = []
  strings_end = 0
  at = HEADER_SIZE
  for _ in 0...count
    return error(BAD_COMMANDS) if at + 8 > commands_end

    length = u32(base, at + 4)
    return error(BAD_COMMANDS) if length < 8 or length % 8 != 0 or at + length > commands_end

    kind = u32(base, at)
    if kind == SEGMENT_64
      segments = segments.push(try read_segment(base, at, length))
    elsif kind == SYMTAB or kind == UUID
      return error(BAD_COMMANDS) if length != 24

      if kind == UUID
        uuids = uuids.push(at)
      else
        stop = u32(base, at + 16) + u32(base, at + 20)
        if stop > strings_end
          strings_end = stop
        end
      end
    elsif kind == CODE_SIGNATURE
      return error(BAD_COMMANDS) if length != 16

      signatures = signatures.push(at)
    end

    at += length
  end

  return error(BAD_COMMANDS) if at != commands_end or signatures.size > 1

  ok(Commands(segments: segments, uuids: uuids, signatures: signatures, strings_end: strings_end))
end

def read_segment(base: Bytes, at: Int, length: Int) -> Result[Segment]
  return error(BAD_COMMANDS) if length < SEGMENT_SIZE

  sections = u32(base, at + 64)
  return error(BAD_COMMANDS) if length != SEGMENT_SIZE + sections * SECTION_SIZE

  memory = u64(base, at + 24)
  ok(
    Segment(
      at: at,
      name: base.slice(at + 8, 16),
      memory: memory,
      memory_end: memory + u64(base, at + 32),
      offset: u64(base, at + 40),
      size: u64(base, at + 48),
      sections: sections,
    ),
  )
end

def named(segments: List[Segment], name: String) -> Result[Segment]
  wanted = name.bytes + zeros(16 - name.length)
  found = segments.select do |segment: Segment| segment.name == wanted end
  return error("it does not have one #{name}") if found.size != 1

  ok(found[0])
end

def before?(segment: Segment, last: Segment) -> Bool
  segment.memory_end <= last.memory and segment.offset + segment.size <= last.offset
end

# Whether the 16 bytes after the load commands can hold one more: no section of __TEXT has them, and they are zeros.
def free?(base: Bytes, text: Segment, at: Int) -> Bool
  return false if text.sections == 0 or at + 16 > text.size

  for section in 0...text.sections
    return false if u32(base, text.at + SEGMENT_SIZE + section * SECTION_SIZE + 48) < at + 16
  end

  base.slice(at, 16).to_a.all? do |byte: Int| byte == 0 end
end

def find_slot(base: Bytes, layout: Layout) -> Result[Int]
  found = CarriedFile.places(base, CarriedFile.magic())
  return error("it has no place for a program") if found.size != 1

  at = found[0]
  stop = at + CarriedFile.SLOT_SIZE
  inside = layout.segments.any? do |segment: Segment|
    segment.at != layout.linkedit.at and segment.offset <= at and stop <= segment.offset + segment.size
  end

  return error("its slot is not in a segment") if at < layout.commands_end + 16 or !inside

  numbers = base.slice(at + CarriedFile.MAGIC_SIZE, CarriedFile.SLOT_SIZE - CarriedFile.MAGIC_SIZE)
  return error("it carries a program already") if numbers.to_a.any? do |byte: Int| byte != 0 end

  ok(at)
end

# The first `size` bytes of `base` with the edits, which do not overlap.
def changed(base: Bytes, size: Int, edits: List[Edit]) -> Result[List[Bytes]]
  parts: List[Bytes] = []
  at = 0
  for edit in edits.sort_by(&edit_place)
    parts = parts.push(base.slice(at, edit.at - at)).push(try Bytes.from_list(edit.bytes))
    at = edit.at + edit.bytes.size
  end

  ok(parts.push(base.slice(at, size - at)))
end

# The UUID of the program: from the old one and the payload, so the same input gives the same one. Its version is 8, a
# hash of another kind (RFC 9562).
def build_uuid(old: Bytes, payload: CarriedFile.Payload) -> List[Int]
  hash = OpenSSL.Digest.sha256(Bytes.concat([old].concat(payload.pieces))).to_a
  hash.take(16).set(6, hash[6] % 16 + 0x80).set(8, hash[8] % 64 + 0x80)
end

def edit_place(edit: Edit) -> Int = edit.at

def signature_size(limit: Int, name: String) -> Int
  BLOB_SIZE + DIRECTORY_SIZE + name.bytes.size + 1 + ((limit + PAGE - 1) / PAGE) * HASH_SIZE
end

# The signature of `signed` in `size` bytes: a SuperBlob with one CodeDirectory, which has the hash of each page. Its
# numbers are big-endian. `text` is the size of __TEXT.
def signature(signed: Bytes, size: Int, name: String, text: Int) -> Result[Bytes]
  hashes: List[Bytes] = []
  at = 0
  while at < signed.size
    hashes = hashes.push(OpenSSL.Digest.sha256(signed.slice(at, (signed.size - at).clamp(0, PAGE))))
    at += PAGE
  end

  used = signature_size(signed.size, name)
  names = DIRECTORY_SIZE + name.bytes.size + 1
  blob = [EMBEDDED_SIGNATURE, used, 1, 0, BLOB_SIZE]
  directory = [
    CODE_DIRECTORY,
    used - BLOB_SIZE,
    DIRECTORY_VERSION,
    ADHOC,
    names,
    DIRECTORY_SIZE,
    0,
    hashes.size,
    signed.size,
  ]

  kinds = [HASH_SIZE, SHA256, 0, PAGE_BITS]
  # No scatter, no team and no 64-bit limit; then the start, the size and the flags of __TEXT.
  rest = [0, 0, 0, 0, 0, 0, 0, 0, 0, text, 0, MAIN_BINARY]
  head = try Bytes.from_list(big(blob).concat(big(directory)).concat(kinds).concat(big(rest)))
  ok(Bytes.concat([head, name.bytes, zeros(1)].concat(hashes).push(zeros(size - used))))
end

def zeros(count: Int) -> Bytes = (String.from_code(0) * count).bytes

def round_up(size: Int, unit: Int) -> Int = ((size + unit - 1) / unit) * unit

def words(numbers: List[Int]) -> List[Int] = numbers.flat_map(&Wire.u32)

def big(numbers: List[Int]) -> List[Int] = numbers.flat_map do |number: Int| Wire.u32(number).reverse end

def u32(data: Bytes, at: Int) -> Int
  data[at] + data[at + 1] * 256 + data[at + 2] * 65_536 + data[at + 3] * 16_777_216
end

# A number of 8 bytes. One of 2^61 or more is read as another one near 2^61, so that a sum of two does not overflow: no
# file and no program is as large.
def u64(data: Bytes, at: Int) -> Int = u32(data, at) + u32(data, at + 4).clamp(0, 536_870_911) * 4_294_967_296
