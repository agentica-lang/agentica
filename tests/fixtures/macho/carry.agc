import CarriedFile from "../../../compiler/bytecode/carried_file"
import ExeMacho from "../../../compiler/bytecode/exe_macho"
import SaveFile from "../../../compiler/io/save_file"

# Makes BASE.out of the program in `program`, the name in `name` and each file BASE of the working folder that the
# arguments give; one line each says what it did (tests/test_exe_macho.py).
def main() -> Void
  program = read("program")
  payload = CarriedFile.payload(["--max-depth", "9"], "".bytes, program).unwrap!
  name = String.from_bytes(read("name")).unwrap!
  for base in System.args()
    case ExeMacho.carry(read(base), payload, name)
      ok(pieces) ->
        write("#{base}.out", Bytes.concat(pieces))
        puts("made")

      error(why) -> puts("refused #{why.message}")
    end
  end
end

# File.binread takes at most 16 MiB, and the real binary has more.
def read(path: String) -> Bytes
  file = File.open(path, "read", 60_000).unwrap!
  pieces: List[Bytes] = []
  while true
    piece = File.read_bytes(file, 1_048_576, 60_000).unwrap!
    break if piece.empty?

    pieces = pieces.push(piece)
  end

  File.close(file, 60_000).unwrap!
  Bytes.concat(pieces)
end

def write(path: String, data: Bytes) -> Void
  out = File.open(path, "write", 60_000).unwrap!
  SaveFile.write_all(out, data, 60_000).unwrap!
  File.close(out, 60_000).unwrap!
end
