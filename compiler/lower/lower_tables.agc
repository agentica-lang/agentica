## The tables of the lowering that are plain data: the builtins the VM implements, the operator instructions, and the
## builtin structs the VM can build. tests/test_frontend_lower.py compares VM_BUILTINS with a frozen copy.

## The builtins that lowering writes with no builtin of their own (lower_codec): the methods of a codec, which call
## JSON.decode, JSON.schema, JSON.encode and JSON.from with other arguments than theirs, or read a field of the codec
## record.
CODEC_BUILTINS = Set.new(["Codec.decode", "Codec.encode", "Codec.from", "Codec.members", "Codec.schema"])

## The builtins of the VM that lowering writes with no catalog row: `value.name` and `Type.parse` on an enum.
ENUM_NAME = "Enum.name"
ENUM_PARSE = "Enum.parse"

## The name of a `const` that holds a variant id (the first argument of Enum.parse): the REPL renumbers its imm.
VARIANT_CONST = "variant"

## The name of a `const` that holds a C layout or signature with the numbers of structs and enums in it
## ("{N:CODES}", "{S<n>=SHAPE}", lower_native.agc): the REPL renumbers its text.
NATIVE_CONST = "native"

## The fewest arms that test a variant for a case to jump through a table on the variant (`jump-variant`) instead of
## trying the arms in order.
TABLE_ARMS = 3

## The fields of the Codec.Info record that T.codec builds (builtins_data.agc), by position.
CODEC_NAME = 0
CODEC_MEMBERS = 1

## The `implementation` names of the builtins the VM has. A call of any other builtin is LOWER-UNSUPPORTED.
VM_BUILTINS = Set.new([
  "puts", "IO.print", "IO.warn", "IO.inspect", "IO.gets", "IO.gets!", "IO.read", "IO.read_bytes.bytes", "IO.flush",
  "IO.eof?", "System.args", "System.exit", "System.env", "System.os", "System.pid", "String.from_int",
  "String.from_float", "ok", "error", "Result.ok?", "Result.unwrap!", "Result.unwrap_or", "Result.message", "List.map",
  "List.filter", "List.reduce", "List.each", "List.any?", "List.all?", "List.sort_by", "Range.size", "Range.to_a",
  "Range.include?", "Range.each", "Range.first", "Range.last", "Int.times", "Int.upto", "Int.downto", "List.size",
  "List.append", "List.set", "List.repeat", "List.concat", "List.take", "List.drop", "List.at", "List.reverse",
  "List.sort", "Map.has_key?", "Map.keys", "Map.size", "Map.put", "Map.get", "Map.get.optional", "Map.delete",
  "Map.values", "Set.new", "Set.add", "Set.delete", "Set.include?", "Set.size", "Set.empty?", "Set.to_a", "Set.union",
  "Set.intersection", "Set.difference", "Set.subset?", "String.length", "String.bytesize", "String.upcase",
  "String.downcase", "String.trim", "String.split", "String.join", "String.contains?", "String.starts_with?",
  "String.ends_with?", "String.replace", "String.slice", "String.index_of.optional", "String.at", "String.reverse",
  "String.code", "String.from_code", "String.from_bytes.bytes", "String.to_int", "String.to_int!", "String.to_float",
  "String.to_float!", "Float.from_int", "Float.to_int", "Float.to_int!", "Int.bit_and", "Int.bit_or", "Int.bit_xor",
  "Int.bit_not", "Int.shift_left", "Int.shift_right", "Int.shift_right_unsigned", "Float.to_bits64",
  "Float.from_bits64", "Int.from_narrow", "Int.to_int8", "Int.to_int8!", "Int.to_int16", "Int.to_int16!",
  "Int.to_int32", "Int.to_int32!", "Int.to_uint8", "Int.to_uint8!", "Int.to_uint16", "Int.to_uint16!", "Int.to_uint32",
  "Int.to_uint32!", "Int.wrapping_add", "Int.wrapping_sub", "Int.wrapping_mul", "Int.wrap_int8", "Int8.wrapping_add",
  "Int8.wrapping_sub", "Int8.wrapping_mul", "Int8.shift_left", "Int8.shift_right_unsigned", "Int.wrap_int16",
  "Int16.wrapping_add", "Int16.wrapping_sub", "Int16.wrapping_mul", "Int16.shift_left", "Int16.shift_right_unsigned",
  "Int.wrap_int32", "Int32.wrapping_add", "Int32.wrapping_sub", "Int32.wrapping_mul", "Int32.shift_left",
  "Int32.shift_right_unsigned", "Int.wrap_uint8", "UInt8.wrapping_add", "UInt8.wrapping_sub", "UInt8.wrapping_mul",
  "UInt8.shift_left", "UInt8.bit_not", "Int.wrap_uint16", "UInt16.wrapping_add", "UInt16.wrapping_sub",
  "UInt16.wrapping_mul", "UInt16.shift_left", "UInt16.bit_not", "Int.wrap_uint32", "UInt32.wrapping_add",
  "UInt32.wrapping_sub", "UInt32.wrapping_mul", "UInt32.shift_left", "UInt32.bit_not", "UInt64.to_int",
  "UInt64.to_int!", "UInt64.to_float", "UInt64.from_narrow", "Int.to_uint64", "Int.to_uint64!", "Int.wrap_uint64",
  "UInt64.bit_and", "UInt64.bit_or", "UInt64.bit_xor", "UInt64.bit_not", "UInt64.shift_left", "UInt64.shift_right",
  "UInt64.wrapping_add", "UInt64.wrapping_sub", "UInt64.wrapping_mul", "Time.now_ms", "Time.monotonic_ms",
  "Time.monotonic_ns", "Time.Date.new", "Time.TimeOfDay.new", "Time.NaiveDateTime.new", "Time.DateTime.new",
  "Time.Date.leap?", "Time.Date.days_in_month", "Random.int", "Random.float", "JSON.parse", "JSON.encode", "JSON.from",
  "JSON.object", "JSON.array", "JSON.null", "JSON.null?", "JSON.get", "JSON.at", "JSON.string", "JSON.int",
  "JSON.kind", "JSON.float", "JSON.bool", "JSON.list", "JSON.decode", "JSON.schema", "JSON.node", "File.open",
  "File.read_bytes.bytes", "File.read_line", "File.write", "File.write_bytes.bytes", "File.flush", "File.close",
  "File.each_line", "File.read_text", "File.sha256.bytes", "File.replace", "File.seek", "File.write_text",
  "File.append_text", "File.stat", "File.lstat", "File.try_lock", "Zlib.deflate.bytes", "Zlib.inflate.bytes",
  "Zlib.gzip.bytes", "Zlib.gunzip.bytes", "Zlib.crc32.bytes", "Dir.list", "Dir.mkdir", "Dir.mkdir_private", "Path.cwd",
  "Path.join", "Path.resolve", "Path.real", "Path.remove", "Path.rename", "ATS.new", "ATS.put", "ATS.put_new",
  "ATS.get", "ATS.has_key?", "ATS.delete", "ATS.clear", "ATS.add", "ATS.push", "ATS.size", "ATS.keys", "ATS.to_map",
  "Task.spawn", "Task.spawn_owning", "Task.await", "Task.sleep", "Channel.new", "Channel.send", "Channel.recv",
  "Channel.close", "Channel.closed?", "Channel.empty?", "Channel.address", "Address.send", "Process.spawn.options",
  "Process.send", "Process.send_bytes.bytes", "Process.read_line", "Process.read_bytes.bytes", "Process.close_stdin",
  "Process.wait", "Process.close", "TCP.connect", "TCP.listen", "TCP.accept", "TCP.local_port", "TCP.remote_address",
  "TCP.remote_port", "TCP.close_listener", "TCP.send", "TLS.alpn", "TCP.send_bytes.bytes", "TCP.recv_bytes.bytes",
  "TCP.read_line", "TCP.close", "TLS.connect", "TLS.listen", "TLS.client_context", "TLS.server_context", "TLS.upgrade",
  "HttpWire.clean_eof?", "HttpWire.connect_context", "DNS.lookup", "HttpWire.upgrade_context", "HttpWire.chunked",
  "HttpWire.chunk.bytes", "HttpWire.chunk_read", "HttpWire.idle?", "HttpWire.read_head.bytes",
  "HttpWire.read_response", "HttpWire.encode_request", "HttpWire.encode_response", "HttpWire.error_answer",
  "HttpWire.close_write", "HttpWire.server", "HttpWire.accept", "HttpWire.spawn", "HttpWire.stop", "HttpWire.stopping",
  "HttpWire.close_server", "HttpWire.wait", "HttpWire.local_port", "LogRegistry.level", "LogRegistry.floor",
  "LogRegistry.set_level", "LogRegistry.lowest", "LogRegistry.install_default", "LogRegistry.attach",
  "LogRegistry.detach", "LogRegistry.names", "LogRegistry.handlers", "LogRegistry.task_id", "RegexEngine.search",
  "Process.spawn_captured.options", "Process.output", "Task.pending_count", "Process.spawn_channel.options",
  "Process.channel_read_line", "Process.channel_send", "Process.channel_close", "Process.read_available",
  "Process.parent_read_line", "Process.parent_send", "Task.await_result", "Task.unobserved_crash", "Test.test",
  "Test.run", "Test.eq", "Test.ok?", "Test.error?", "Test.assert", "FrontEnd.hand_off.bytes", "FrontEnd.std_source",
  "FrontEnd.stdin_bytes.bytes", "FrontEnd.spawn_session", "FrontEnd.serve_session", "Task.map", "Task.cancel",
  "Profile.measure", "Profile.steps", "Std.source", "String.compare", "OpenSSL.Random.hex", "OpenSSL.Random.uuid",
  "Base64.encode64.bytes", "Base64.strict_encode64.bytes", "Base64.urlsafe_encode64.bytes", "Base64.decode64.bytes",
  "Base64.strict_decode64.bytes", "Base64.urlsafe_decode64.bytes", "OpenSSL.Digest.hexencode.bytes",
  "OpenSSL.Digest.hexdecode.bytes", "OpenSSL.Digest.md5.bytes", "OpenSSL.Digest.md5_hexdigest.bytes",
  "OpenSSL.Digest.sha1.bytes", "OpenSSL.Digest.sha1_hexdigest.bytes", "OpenSSL.Digest.sha256.bytes",
  "OpenSSL.Digest.sha256_hexdigest.bytes", "OpenSSL.Digest.sha512.bytes", "OpenSSL.Digest.sha512_hexdigest.bytes",
  "OpenSSL.HMAC.sha256.bytes", "OpenSSL.HMAC.sha256_hexdigest.bytes", "OpenSSL.HMAC.sha512.bytes",
  "OpenSSL.HMAC.sha512_hexdigest.bytes", "OpenSSL.Random.random_bytes.bytes", "OpenSSL.HMAC.secure_compare.bytes",
  "OpenSSL.Cipher.des_ede3_cbc_encrypt", "OpenSSL.Cipher.des_ede3_cbc_decrypt", "OpenSSL.CMAC.aes",
  "OpenSSL.CMAC.des_ede3", "OpenSSL.Cipher.aes_256_gcm_encrypt", "OpenSSL.Cipher.aes_256_gcm_decrypt",
  "OpenSSL.KDF.pbkdf2_hmac_sha256", "OpenSSL.KDF.scrypt", "Random.seed", "Native.wait_readable",
  "Native.wait_writable", "Native.load", "Native.load_declared", "Native.function?", "Native.callback", "Native.close",
  "Native.closed?", "Native.null", "Native.null?", "Native.pointer", "Native.address", "Native.offset",
  "Native.memory_pointer", "Native.from_string", "Native.size_of", "Native.get_struct", "Native.put_struct",
  "Native.free", "Native.get_int8", "Native.get_int16", "Native.get_int32", "Native.get_int64", "Native.get_uint8",
  "Native.get_uint16", "Native.get_uint32", "Native.get_float32", "Native.get_float64", "Native.get_pointer",
  "Native.put_int8", "Native.put_int16", "Native.put_int32", "Native.put_int64", "Native.put_float32",
  "Native.put_float64", "Native.put_pointer", "Native.put_string", "Native.get_array_of_int32",
  "Native.get_array_of_int64", "Native.get_array_of_float32", "Native.get_array_of_float64",
  "Native.put_array_of_int32", "Native.put_array_of_int64", "Native.put_array_of_float32",
  "Native.put_array_of_float64", "Native.get_string", "Native.get_bytes.bytes", "Native.put_bytes.bytes", "__fail_arg",
  "__lazy_channel", "__lazy_chunk_while", "__lazy_count", "__lazy_each", "__lazy_file", "__lazy_find",
  "__lazy_flat_map", "__lazy_group", "__lazy_list", "__lazy_map", "__lazy_produce", "__lazy_range", "__lazy_reduce",
  "__lazy_test", "__lazy_to_a", "__lazy_with_index", "__lazy_write_lines", "__lazy_chunks.bytes", "__lazy_zlib.bytes",
  "__lazy_write_bytes.bytes", "Bytes.from_list", "Bytes.to_a", "Bytes.length", "Bytes.at", "Bytes.slice", "Bytes.take",
  "Bytes.drop", "Bytes.equal", "Bytes.plus", "Bytes.concat", "String.bytes", "Optional.equal", "Value.equal",
  "Bytes.decode", "String.encode", "Native.mutex", "Native.Mutex.synchronize", "Int.abs", "Int.pow", "Int.gcd",
  "Int.clamp", "Float.abs", "Float.floor", "Float.ceil", "Float.round", "Float.clamp", "Math.sqrt", "Math.exp",
  "Math.log", "Math.log10", "Math.sin", "Math.cos", "String.multiply", "Task.current", "Task.id", "Task.monitor",
  "OpenSSL.RSA.public_encrypt_oaep", "String.edit_distance", "String.jaro_winkler", "Error.is_a?", "System.subscribe",
  "System.signal_number", "Task.monitor_ref", "Format.int", "Format.float", "Format.text", "Process.signal",
  "Process.spawn_group", "Process.signal_group", "System.signal", "Process.poll_line", "ActorInbox.spawn",
  "ActorInbox.get", "ActorInbox.send", "ActorInbox.reply", "BddScenario.srand", "BddScenario.uncount", "TCP.write",
  "TCP.write_bytes.bytes", "TCP.flush", "TCP.write_limit", "BddScenario.budget", "String.interpolated.bytes",
  "Native.arena", "Bytes.concat.parts", "Bytes.build", "Bytes.Builder.write", "Process.resize", "Bytes.scrub",
  "Bytes.incomplete_utf8_length", "Time.at", "Time.at_us", "Time.now", "Time.DateTime.to_i", "Time.DateTime.to_us",
  "Time.DateTime.getlocal", "Time.DateTime.getutc", "Time.NaiveDateTime.assume_offset", "Time.DateTime.naive_of",
  "Time.DateTime.to_date", "Time.NaiveDateTime.to_date", "Time.Date.format_iso8601", "Time.TimeOfDay.format_iso8601",
  "Time.NaiveDateTime.format_iso8601", "Time.DateTime.format_iso8601", "Time.Date.iso8601", "Time.TimeOfDay.iso8601",
  "Time.NaiveDateTime.iso8601", "Time.DateTime.iso8601", "Time.Date.add_days", "Time.NaiveDateTime.add_days",
  "Time.DateTime.add_days", "Time.NaiveDateTime.add_us", "Time.DateTime.add_us", "Time.Date.days_between",
  "Time.DateTime.us_between", "Time.NaiveDateTime.us_between", "Time.compare", "Time.compare_naive",
  "Time.compare_date", "Time.compare_time", "Time.Date.cwday", "Time.Date.yday", "Time.Date.strftime",
  "Time.TimeOfDay.strftime", "Time.NaiveDateTime.strftime", "Time.DateTime.strftime", "Path.replace", "Process.pid",
  "System.program_name", "Ref.new", "Task.spawn_link", "Float.to_float32", "Int.to_float32", "Float32.to_f",
  "Float32.to_bits", "Float32.from_bits", "Term.encode", "Term.decode", "Terminal.raw", "Terminal.size",
  "Terminal.tty?", "Enum.name", "Enum.parse", "File.chmod", "File.symlink", "File.readlink", "File.copy",
  "System.hostname", "Bytes.index", "Bytes.to_i", "System.executable", "File.binread", "Test.skip", "Task.link",
  "Task.unlink", "Task.trap_exit", "OpenSSL.PKey.generate_key", "OpenSSL.PKey.new_raw_private_key",
  "OpenSSL.PKey.new_raw_public_key", "OpenSSL.PKey.read", "OpenSSL.PKey.public_key", "OpenSSL.PKey.raw_private_key",
  "OpenSSL.PKey.raw_public_key", "OpenSSL.PKey.private_to_pem", "OpenSSL.PKey.public_to_pem", "OpenSSL.PKey.algorithm",
  "OpenSSL.PKey.private?", "OpenSSL.PKey.sign", "OpenSSL.PKey.verify", "OpenSSL.PKey.sign_pss",
  "OpenSSL.PKey.verify_pss", "OpenSSL.PKey.derive", "OpenSSL.PKey.from_jwk", "OpenSSL.PKey.public_to_jwk",
  "OpenSSL.PKey.private_to_jwk", "OpenSSL.PKey.sign_jws", "OpenSSL.PKey.verify_jws", "Task.demonitor", "Task.alive?",
  "File.sync", "UDP.bind", "UDP.local_port", "UDP.send", "UDP.recvfrom", "UDP.close", "UDP.connect", "Dir.sync",
  "File.truncate", "GC.start", "GC.stat",
])

## The instruction of an operator on two Ints, by the token kind of the operator. `>` and `>=` use the instruction of
## `<` and `<=` with the operands swapped.
INT_OPS: Map[String, String] = {
  "plus": "add-i", "minus": "sub-i", "multiply": "mul-i", "divide": "div-i", "modulo": "mod-i", "less": "lt-i",
  "less-equal": "le-i", "greater": "lt-i", "greater-equal": "le-i",
}

## The same for two UInt64.
UINT64_OPS: Map[String, String] = {
  "plus": "add-u", "minus": "sub-u", "multiply": "mul-u", "divide": "div-u", "modulo": "mod-u", "less": "lt-u",
  "less-equal": "le-u", "greater": "lt-u", "greater-equal": "le-u",
}

## The most parts of an interpolation that `.bytes` writes with one builtin (INTERPOLATED_PARTS in vm/bytes.c).
INTERPOLATED_PARTS = 8

## The most parts that one Bytes.concat.parts joins, from `Bytes.concat([...])` or `a + b + c` (CONCAT_PARTS in
## vm/bytes.c).
CONCAT_PARTS = 8

## The operators on two Strings: only `+` (`String * Int` is the builtin String.multiply, lower_expr.agc).
STRING_OPS: Map[String, String] = {"plus": "concat"}

## The same for two Floats.
FLOAT_OPS: Map[String, String] = {
  "plus": "add-f", "minus": "sub-f", "multiply": "mul-f", "divide": "div-f", "less": "lt-f", "less-equal": "le-f",
  "greater": "lt-f", "greater-equal": "le-f",
}

## The builtins that take a type of an extern block as a string: a type name argument lowers to the layout code of its
## C struct, or to the signature of its callback (Native.callback), and Native.put_struct gets the layout of its
## value's struct as one more argument (lower_expr.agc).
NATIVE_LAYOUTS = Set.new(["Native.size_of", "Native.get_struct", "Native.put_struct", "Native.callback"])

## The builtin records the VM can build as structs, in the order the struct table lists the ones a program uses.
BUILTIN_STRUCTS = [
  "File.Info", "HttpWire.Header", "HttpWire.Request", "HttpWire.Response", "HttpWire.ClientOptions",
  "HttpWire.ServerOptions", "Process.Output", "LogRegistry.Event", "HttpWire.Head", "HttpWire.Chunk", "HttpWire.Reply",
  "HttpWire.ResponseHead", "StructMember", "Codec.Info", "TLS.ClientOptions", "TLS.ServerOptions", "TaskDown",
  "Process.Options", "Error", "Time.Date", "Time.TimeOfDay", "Time.NaiveDateTime", "Time.DateTime", "Terminal.Size",
  "UDP.Datagram", "GC.Stat",
]

## The builtin structs that another one has a field of: using the key also puts these in the table.
STRUCT_NEEDS: Map[String, List[String]] = {
  "HttpWire.Response": ["HttpWire.Header"],
  "HttpWire.Request": ["HttpWire.Header"],
  "HttpWire.Head": ["HttpWire.Header"],
  "HttpWire.ResponseHead": ["HttpWire.Header"],
  "Codec.Info": ["StructMember"],
}

## The most items one `list` instruction gathers and the most entries one `map` instruction gathers; larger literals
## are built in chunks.
MAX_CHUNK = 255

## The smallest and largest Int, and the digits of the first (a literal `9223372036854775808` is the digits of an Int
## that does not fit).
INT_MIN = -9_223_372_036_854_775_807 - 1
INT_MAX = 9_223_372_036_854_775_807
INT_MIN_DIGITS = "9223372036854775808"
