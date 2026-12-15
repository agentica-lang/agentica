## The method tables and help texts of the checker, as data. Edited by hand now; it was generated once from the tables
## of the former front end. tests/test_frontend_check.py compares it with a frozen copy (`tools/refreeze.py`).
## A key `Kind.name` pairs the kind of the receiver (String, List, ...) with a method name.

## The builtin module that holds the methods of each receiver kind.
def method_modules() -> Map[String, String]
  {
    "ATS": "ATS",
    "Address": "Address",
    "Builder": "Bytes.Builder",
    "Bytes": "Bytes",
    "Channel": "Channel",
    "Codec": "Codec",
    "Error": "Error",
    "Float": "Float",
    "Float32": "Float32",
    "Int": "Int",
    "Int16": "Int16",
    "Int32": "Int32",
    "Int8": "Int8",
    "UInt16": "UInt16",
    "UInt32": "UInt32",
    "UInt64": "UInt64",
    "UInt8": "UInt8",
    "Json": "JSON",
    "Lazy": "Lazy",
    "List": "List",
    "Map": "Map",
    "Mutex": "Native.Mutex",
    "Optional": "Optional",
    "Range": "Range",
    "Result": "Result",
    "Set": "Set",
    "String": "String",
  }
end

## The method names that are another builtin; `self` means the method returns the receiver.
def method_aliases() -> Map[String, String]
  {
    "ATS.length": "ATS.size",
    "Bytes.size": "Bytes.length",
    "Error.kind_of?": "Error.is_a?",
    "Lazy.collect": "Lazy.map",
    "Lazy.detect": "Lazy.find",
    "Lazy.inject": "Lazy.reduce",
    "Lazy.select": "Lazy.filter",
    "List.collect": "List.map",
    "List.detect": "List.find",
    "List.inject": "List.reduce",
    "List.length": "List.size",
    "List.member?": "List.include?",
    "List.push": "List.append",
    "List.select": "List.filter",
    "Map.include?": "Map.has_key?",
    "Map.key?": "Map.has_key?",
    "Map.length": "Map.size",
    "Map.member?": "Map.has_key?",
    "Map.select": "Map.filter",
    "Range.collect": "Range.map",
    "Range.detect": "Range.find",
    "Range.inject": "Range.reduce",
    "Range.length": "Range.size",
    "Range.member?": "Range.include?",
    "Set.length": "Set.size",
    "Set.member?": "Set.include?",
    "String.size": "String.length",
    "String.to_s": "self",
    "Task.alive?": "Task.alive?",
    "Task.id": "Task.id",
    "Time.Date.iso8601": "Time.Date.format_iso8601",
    "Time.DateTime.iso8601": "Time.DateTime.format_iso8601",
    "Time.NaiveDateTime.iso8601": "Time.NaiveDateTime.format_iso8601",
    "Time.TimeOfDay.iso8601": "Time.TimeOfDay.format_iso8601",
  }
end

## The aliases of `method_aliases` that are a second Ruby name of a builtin whose own name is Ruby already: Ruby has
## both `length` and `size`, `map` and `collect`, so Agentica accepts both and its texts show the name of the builtin
## (`map`, `reduce`, `find`, `include?`, `size`). Every other alias is the Ruby name of a builtin that has a different
## name here (`select` for `List.filter`, `key?` for `Map.has_key?`), and the texts show it.
def ruby_synonyms() -> List[String]
  [
    "ATS.length", "Bytes.size", "Error.kind_of?", "Lazy.collect", "Lazy.detect", "Lazy.inject", "List.collect",
    "List.detect", "List.inject", "List.length", "List.member?", "Map.include?", "Map.length", "Map.member?",
    "Range.collect", "Range.detect", "Range.inject", "Range.length", "Range.member?", "Set.length", "Set.member?",
    "String.size",
  ]
end

## The help for a name used as a function or type that another language has.
def foreign_names() -> Map[String, String]
  {
    "Array.new": "use a list literal with a type: xs: List[Int] = []",
    "Enumerator.new": (
      "write the producer as a task that sends into a channel: ch: Channel[Int] = Channel.new(8), " +
      "Task.spawn(&produce, ch), then ch.recv(timeout_ms)"
    ),
    "Fiber.new": (
      "write the producer as a task that sends into a channel: ch: Channel[Int] = Channel.new(8), " +
      "Task.spawn(&produce, ch), then ch.recv(timeout_ms)"
    ),
    "Float.from_int": "use n.to_f",
    "Float.to_string": "use x.to_s",
    "Hash.new": "use a map literal with a type: m: Map[String, Int] = {}",
    "Int.parse": "use s.to_i (a Result) or s.to_i!",
    "Int.to_float": "use n.to_f",
    "Int.to_string": "use n.to_s",
    "List.empty": "use a list literal with a type: xs: List[Int] = []",
    "List.new": "use a list literal with a type: xs: List[Int] = []",
    "Map.empty": "use a map literal with a type: m: Map[String, Int] = {}",
    "Map.new": "use a map literal with a type: m: Map[String, Int] = {}",
    "Math.abs": "use n.abs",
    "Math.ceil": "use x.ceil",
    "Math.floor": "use x.floor",
    "Math.max": "use [a, b].max.unwrap!, or n.clamp(min, max) to keep n in a range",
    "Math.min": "use [a, b].min.unwrap!, or n.clamp(min, max) to keep n in a range",
    "Math.pow": "use n.pow(exponent) on an Int",
    "Math.round": "use x.round",
    "Math.tan": (
      "Math has sqrt, exp, log, log10, sin and cos; declare tan from C (on Linux, extern \"libm.so.6\") with " +
      "def tan(x: C.Double) -> C.Double"
    ),
    "Mutex.new": "keep the state in one owner task that receives messages on a Channel, and send it requests",
    "None": "use nil",
    "Parallel.map": "use Task.map(items, limit, timeout_ms) do |x| ... end, where the block gives a Result",
    "Request": "a std/http handler takes an HTTP.Request: def handle(request: HTTP.Request) -> Result[HTTP.Response]",
    "Set.empty": "write Set.new([]) where the type is known: seen: Set[Int] = Set.new([])",
    "SizedQueue.new": "use Channel.new(capacity): ch: Channel[Int] = Channel.new(8)",
    "String.from_float": "use x.to_s",
    "String.from_int": "use n.to_s",
    "String.join": "use list.join(separator)",
    "String.to_bytes": "use s.bytes",
    "Task.async": "use Task.spawn(&f, arg), and Task.await(task) for its result",
    "Task.async_stream": "use Task.map(items, limit, timeout_ms) do |x| ... end, where the block gives a Result",
    "Thread.new": "use Task.spawn do ... end (or Task.spawn(&f, arg)), and Task.await(task) for its result",
    "break": "break is a statement on its own line inside while or for",
    "continue": "write next, on its own line, to skip to the next iteration",
    "elif": "write elsif: if a ... elsif b ... else ... end",
    "elseif": "write elsif: if a ... elsif b ... else ... end",
    "float": "use n.to_f for an Int, s.to_f (a Result) or s.to_f! for a String",
    "input": "use gets, which returns Result[String]; gets! halts at the end of input",
    "inspect": "use x.inspect for the debug text, or IO.inspect(x) to print it and get x back",
    "int": "use s.to_i or f.to_i (both give a Result), or s.to_i! / f.to_i! to halt on failure",
    "len": "use x.length or x.size, which both work on a String, List, Map, Set and Range",
    "next": "next is a statement on its own line inside while or for",
    "nil?": "compare with nil: x == nil",
    "null": "use nil",
    "printf": "use puts(format(\"%5.2f\", x)); format is Ruby's format",
    "println": "use puts(x)",
    "range": "write a range: a..b includes b, a...b excludes it, as in for i in 0...n",
    "read_line": "use gets, which returns Result[String]; gets! halts at the end of input",
    "readline": "use gets, which returns Result[String]; gets! halts at the end of input",
    "sprintf": "use format(\"%5.2f\", x), Ruby's format",
    "str": "use x.to_s, or interpolation: \"\#{x}\"",
  }
end

## The Agentica methods that a foreign method name stands for.
def foreign_methods() -> Map[String, List[String]]
  {
    "contains": ["include?"],
    "endswith": ["end_with?"],
    "include": ["include?"],
    "includes": ["include?"],
    "includes?": ["include?"],
    "len": ["size", "length"],
    "lower": ["downcase"],
    "ok!": ["unwrap!"],
    "startswith": ["start_with?"],
    "to_str": ["to_s"],
    "to_string": ["to_s"],
    "upper": ["upcase"],
    "value": ["unwrap!"],
    "value!": ["unwrap!"],
  }
end

## The help for a method another language has, by receiver kind.
def foreign_kind_methods() -> Map[String, String]
  {
    "Bytes.each_byte": "use b.each do |byte| ... end",
    "Bytes.getbyte": "use b.at(i), or b[i], which halts on a bad index",
    "Bytes.inject": "Bytes has no reduce; use b.to_a.reduce(0) do |acc, x| ... end",
    "Bytes.map": "Bytes has no map; use b.to_a.map do |x| ... end",
    "Bytes.select": "Bytes has no select; use b.to_a.select do |x| ... end",
    "Error.is?": "use e.is_a?(\"db\"), true for the kind db and every db.* kind",
    "Float.max": "use [a, b].max.unwrap!, or x.clamp(min, max) to keep x in a range",
    "Float.min": "use [a, b].min.unwrap!, or x.clamp(min, max) to keep x in a range",
    "Float.to_fixed": "use format(\"%.2f\", x) for a fixed number of digits after the point",
    "Float.to_int": "use x.to_i, which gives a Result",
    "Float.to_int!": "use x.to_i!",
    "Int.ceil": "an Int is already whole; ceil, floor and round are Float methods (x.ceil)",
    "Int.chr": "use String.from_code(n) for the character of a code point",
    "Int.floor": "an Int is already whole; ceil, floor and round are Float methods (x.floor)",
    "Int.max": "use [a, b].max.unwrap!, or n.clamp(min, max) to keep n in a range",
    "Int.min": "use [a, b].min.unwrap!, or n.clamp(min, max) to keep n in a range",
    "Int.round": "an Int is already whole; ceil, floor and round are Float methods (x.round)",
    "Int.to_float": "use n.to_f",
    "List.concat": "join two lists with +: xs + ys is a new list, and both stay as they were",
    "List.contains": "a List has no membership method; use xs.any? do |x| x == value end, or a Set with include?",
    "List.contains?": "a List has no membership method; use xs.any? do |x| x == value end, or a Set with include?",
    "List.include?": "a List has no membership method; use xs.any? do |x| x == value end, or a Set with include?",
    "List.includes": "a List has no membership method; use xs.any? do |x| x == value end, or a Set with include?",
    "List.includes?": "a List has no membership method; use xs.any? do |x| x == value end, or a Set with include?",
    "List.reject": "use xs.select do |x| !cond end to keep the elements that fail the test",
    "Map.contains": "use m.key?(key)",
    "Map.contains?": "use m.key?(key)",
    "Map.includes?": "use m.key?(key)",
    "Map.count": "use m.size",
    "Optional.error?": "an Optional has some? and none?; o.none? tests for a missing value",
    "Optional.message": "an Optional has no message; o.to_result(\"message\") gives a Result that has one",
    "Optional.ok?": "an Optional has some? and none? (m.get(k) and s.index_of(part) give an Optional)",
    "Range.drop": "a range has no drop; use (1..5).to_a.drop(n)",
    "Range.reject": "a range has no reject; use (1..5).select do |x| !cond end",
    "Range.take": "a range has no take; use (1..5).to_a.take(n)",
    "Result.error?": "a Result has ok? and message; write !r.ok? for an error",
    "Set.contains": "use s.include?(x)",
    "Set.contains?": "use s.include?(x)",
    "Set.count": "use s.size",
    "Set.has?": "use s.include?(x)",
    "Set.includes": "use s.include?(x)",
    "Set.includes?": "use s.include?(x)",
    "Set.push": "sets are immutable; use s.add(x) and assign the result: s = s.add(x)",
    "Set.remove": "use s.delete(x) and assign the result: s = s.delete(x)",
    "String.blank?": "compare the trimmed length: s.strip.length == 0",
    "String.char_at": "use s.at(i) to read the character at a zero-based index",
    "String.chomp": "use s.strip to remove surrounding whitespace; IO.gets already drops the line ending",
    "String.chr": "use s.at(0) for the first character",
    "String.concat": "strings are immutable; join two strings with + and assign the result: a = a + b",
    "String.contains?": "use s.include?(part)",
    "String.digit?": "test it with s.to_i (a Result): s.to_i.ok? is true for a whole number, s.to_f.ok? for a decimal",
    "String.count": "count a non-empty part with s.split(part).size - 1; s.length counts the characters",
    "String.drop": "use s.chars.drop(n).join(\"\") for all but the first n characters; n may exceed the length",
    "String.ends_with?": "use s.end_with?(suffix)",
    "String.error?": "error? is not a String method; only a Result has ok? and message (!r.ok? tests for an error)",
    "String.format": "use format(\"%5.2f\", x): the format string is the first argument of the function format",
    "String.gsub": "use s.replace(old, new)",
    "String.index": "use s.index_of(part), which gives an Optional[Int]",
    "String.is_numeric": (
      "test it with s.to_i (a Result): s.to_i.ok? is true for a whole number, s.to_f.ok? for a decimal"
    ),
    "String.isdigit": (
      "test it with s.to_i (a Result): s.to_i.ok? is true for a whole number, s.to_f.ok? for a decimal"
    ),
    "String.lstrip": "use s.strip, which trims both ends",
    "String.match": (
      "there are no regular expressions; use s.include?(part), s.start_with?(part), s.end_with?(part) or " +
      "s.index_of(part)"
    ),
    "String.match?": (
      "there are no regular expressions; use s.include?(part), s.start_with?(part), s.end_with?(part) or " +
      "s.index_of(part)"
    ),
    "String.matches?": (
      "there are no regular expressions; use s.include?(part), s.start_with?(part), s.end_with?(part) or " +
      "s.index_of(part)"
    ),
    "String.numeric?": (
      "test it with s.to_i (a Result): s.to_i.ok? is true for a whole number, s.to_f.ok? for a decimal"
    ),
    "String.ord": "use s.code for the code point of a one-character string",
    "String.rstrip": "use s.strip, which trims both ends",
    "String.scan": (
      "there are no regular expressions; use s.include?(part), s.start_with?(part), s.end_with?(part) or " +
      "s.index_of(part)"
    ),
    "String.scrub": "a String is always valid UTF-8; to replace bad bytes, scrub the Bytes: b.scrub or s.bytes.scrub",
    "String.starts_with?": "use s.start_with?(prefix)",
    "String.sub": "use s.replace(old, new)",
    "String.substr": "use s.slice(start, length) for a part of the text; length is end - start",
    "String.substring": "use s.slice(start, length) for a part of the text; length is end - start",
    "String.take": "use s.chars.take(n).join(\"\") for the first n characters; n may exceed the length",
    "String.to_a": "s.chars gives the characters as a List[String]; s.each_char do |c| ... end visits them",
    "String.to_bytes": "use s.bytes, or s.bytes.to_a for a List[Int]",
    "String.to_float": "use s.to_f, which gives a Result",
    "String.to_float!": "use s.to_f!",
    "String.to_int": "use s.to_i, which gives a Result",
    "String.to_int!": "use s.to_i!",
    "String.to_s": "a String is already text; s.to_s gives the same string",
    "String.trim": "use s.strip",
    "Task.done?": "use !task.alive?: alive? is false once the task has ended",
  }
end

## The attributes that may stand above a struct (docs/grammar/05-syntax.md).
def attributes() -> List[String] = ["Derive"]

## The derivations of `@Derive(...)`: each is a method without arguments of the struct, the std/derive function of that
## name called with the struct, except the derivations of the type.
def derivations() -> List[String] = ["to_map", "key", "from_map"]

## The derivations called on the struct's name with the std/derive function's arguments (`User.from_map(map)`).
def type_derivations() -> List[String] = ["from_map"]
