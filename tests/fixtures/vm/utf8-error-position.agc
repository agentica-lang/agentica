# The error of bytes that are not UTF-8 holds the offset of the first bad byte as details["byte"], the length of the
# valid start, so bytes.slice(0, n) decodes: from Bytes.decode, String.from_bytes, File.read_text and File.read_line.
def bytes_of(list: List[Int]) -> Bytes = Bytes.from_list(list).unwrap!

def show(label: String, data: Bytes, r: Result[String], encoding: String = "UTF-8") -> Void
  case r
    ok(text) -> puts("#{label}: ok #{text.inspect}")
    error(e) ->
      at = e.details["byte"].to_i.unwrap!
      puts("#{label}: #{e.kind} #{e.details} #{e.message}")
      puts("  valid start: #{data.slice(0, at).decode(encoding)}")
  end
end

def main() -> Void
  cases = {
    "at the start": bytes_of([255, 97]),
    "in the middle": "ab".bytes + bytes_of([255]) + "c".bytes,
    "after é": "é".bytes + bytes_of([128]),
    "after €": "x€".bytes + bytes_of([192, 175]),
    "cut at the end": "a😀".bytes + bytes_of([240, 159, 152]),
  }

  cases.each do |label: String, data: Bytes|
    show("decode #{label}", data, data.decode("UTF-8"))
    show("from_bytes #{label}", data, String.from_bytes(data))
  end

  utf16 = bytes_of([0, 104, 216, 0])
  show("utf-16be cut surrogate", utf16, utf16.decode("utf-16be"), "utf-16be")

  dir = System.args()[0]
  path = Path.join([dir, "bad.txt"]).unwrap!
  data = "ok\nab€".bytes + bytes_of([226, 130])
  written = File.open(path, "write") do |f| File.write_bytes(f, data) end
  puts(written)
  show("File.read_text", data, File.read_text(path))
  read = File.open(path) do |f|
    puts(File.read_line(f))
    show("File.read_line", data.drop(3), File.read_line(f))
    ok(nil)
  end

  puts(read.ok?)
end
