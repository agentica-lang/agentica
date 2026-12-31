## The bytes that make a copy of the `agentica` binary carry a program (`agentica build --exe`), as vm/carried.h reads
## them: the slot of the binary, found by its magic, and the program with its options and the image of its kernels.
## io/carried_write.agc writes it.

import Wire from "bytecode_bytes"

## The size of the slot, and of the magic it starts with; the numbers follow the magic.
SLOT_SIZE = 40
MAGIC_SIZE = 16

## The options, the image and the bytecode in the order of the file, and what the slot says of them.
struct Payload
  pieces: List[Bytes]
  length: Int
  crc: Int
end

## The magic of the slot. The binary embeds this source and must hold the magic once, so it is never written whole.
def magic() -> Bytes = ["AGENTICA", "CARRIED"].join("-").bytes

## The offsets of `magic` in `bytes`.
def places(bytes: Bytes, magic: Bytes) -> List[Int]
  # Bytes.index finds one byte: the second of the magic, a G, is the rarest of them in the binary.
  rare = magic.at(1)
  found: List[Int] = []
  from = 1
  while from < bytes.size
    case bytes.index(rare, from)
      some(at) ->
        if at + MAGIC_SIZE - 1 <= bytes.size and bytes.slice(at - 1, MAGIC_SIZE) == magic
          found = found.push(at - 1)
        end

        from = at + 1
      none -> break
    end
  end

  found
end

## The program with its options and the `image` of its kernels (FrontEnd.kernel_image, or empty), or an error when it
## is more than the VM reads.
def payload(options: List[String], image: Bytes, program: Bytes) -> Result[Payload]
  return error("it has more than #{MAX_OPTIONS} option words") if options.size > MAX_OPTIONS

  head = Wire.add(Wire.start(), Wire.u32(options.size))
  for option in options
    head = Wire.add_text(head, option)
  end

  if image.size == 0
    head = Wire.add(head, NO_IMAGE)
  end

  words = try Wire.join(head)
  length = words.size + image.size + program.size
  return error("it is larger than 256 MiB") if length > MAX_BYTES

  crc = 0
  pieces = [words, image, program]
  for part in pieces
    at = 0
    while at < part.size
      piece = part.drop(at).take(CRC_PIECE)
      crc = try Zlib.crc32(piece, crc)
      at += piece.size
    end
  end

  ok(Payload(pieces: pieces, length: length, crc: crc))
end

## The numbers of the slot, for a payload at `offset`.
def numbers(offset: Int, payload: Payload) -> Result[Bytes]
  words = Wire.i64(offset) + Wire.i64(payload.length) + Wire.u32(payload.crc) + Wire.u32(FORMAT)
  Bytes.from_list(words)
end

## The zeros between a binary of `size` bytes and the payload, which starts at a multiple of 16.
def padding(size: Int) -> Bytes = (String.from_code(0) * ((ALIGNMENT - size % ALIGNMENT) % ALIGNMENT)).bytes

private

# AGC_CARRIED_FORMAT, AGC_FRONT_END_MAX_OPTIONS and AGC_MAX_FILE_BYTES of vm/.
FORMAT = 2
# The size of an image of kernels, and the places in it of its table and its first code: a program without one.
NO_IMAGE = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]
MAX_OPTIONS = 64
MAX_BYTES = 268_435_456
ALIGNMENT = 16
# The most bytes that one Zlib.crc32 takes.
CRC_PIECE = 1_048_576
