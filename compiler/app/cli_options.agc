## The options in front of the command or the source file, read left to right, up to the first word that is not an
## option; `--` ends them; an option that takes a value takes the next word whatever it is. `--version` and `-h` answer
## and stop at once, so an option after them is never read. A word that starts with "-" or "+" and has more than one
## character is an option.
##
## `-h` is the only short option, so `-hx` is the help and `-xh` is `unknown switch: -x`. An empty source file name is
## `cannot read `.

import Reply from "cli_reply"
import Texts from "cli_text"

## The option of `build --exe` alone, and what any other use of it gives.
NO_SOURCE = "--no-source"
NO_SOURCE_PLACE = "--no-source goes after build: agentica build --exe --no-source FILE.agc"

## What the options said, and the words after them (the command, or the source file, and its arguments).
struct Options
  style: String
  max_steps: String
  max_heap: String
  max_depth: String
  seed: String
  flush_timeout: String
  schedulers: String
  jit: String
  aot: String
  coverage: String
  deny: List[String]
  native_build: String
  native_prebuilt_only: String
  dump: Bool
  dump_ir: Bool
  no_cache: Bool
  guest: String
  steps: List[String]
  words: List[String]
end

## The result of reading the options: to go on with, or an answer already complete (`--version`, `-h`, a mistake in
## the options).
enum Parsed
  Ready(Options)
  Answer(Reply.Reply)
end

## Reads the options of `arguments`. `version` is what `--version` prints.
def parse(arguments: List[String], version: String) -> Parsed
  options = Options(
    style: "plain",
    max_steps: "",
    max_heap: "",
    max_depth: "",
    seed: "",
    flush_timeout: "",
    schedulers: "",
    jit: "",
    aot: "",
    coverage: "",
    deny: [],
    native_build: "",
    native_prebuilt_only: "",
    dump: false,
    dump_ir: false,
    no_cache: false,
    guest: "",
    steps: [],
    words: [],
  )

  seen: Set[String] = Set.new([])
  at = 0
  while at < arguments.size
    word = arguments[at]
    if word == "--"
      return Parsed.Ready(options.with(words: arguments.drop(at + 1)))
    elsif !option?(word)
      return Parsed.Ready(options.with(words: arguments.drop(at)))
    elsif word == "--help" or (!word.start_with?("--") and word.start_with?("-h"))
      return Parsed.Answer(Reply.printed(Texts.help_text()))
    elsif !word.start_with?("--") and word.length > 1
      return mistake("unknown switch: #{word.slice(0, 2)}")
    elsif word == "--version"
      return Parsed.Answer(Reply.printed("#{version}\n"))
    end

    if native_flag(word) != ""
      flag = native_flag(word)
      return mistake("the #{flag} option can only be specified once") if seen.include?(flag)

      seen = seen.add(flag)
      case native(options, flag, word)
        Applied.Changed(changed) -> options = changed
        Applied.Refused(message) -> return Parsed.Answer(Reply.failed(2, "agentica: #{message}\n"))
      end

      at += 1
      next
    end

    if word == "--aot" or word.start_with?("--aot=")
      return mistake("the --aot option can only be specified once") if seen.include?("--aot")
      return Parsed.Answer(Reply.failed(2, "agentica: #{AOT_FORMS}\n")) if !AOT_WORDS.include?(word)

      seen = seen.add("--aot")
      options = options.with(aot: word.slice(6, word.length - 6))
      at += 1
      next
    end

    return Parsed.Answer(Reply.failed(2, "agentica: #{NO_SOURCE_PLACE}\n")) if word == NO_SOURCE

    taken = values(word)
    if taken < 0
      return mistake("unknown switch: #{word}")
    elsif seen.include?(word) and word != "--steps"
      return mistake("the #{word} option can only be specified once")
    elsif word == "--guest" and at > 0
      return mistake("--guest must be the first option")
    elsif at + taken >= arguments.size
      return mistake("the \"#{word}\" option needs 1 argument, but 0 provided")
    end

    seen = seen.add(word)
    value = ""
    if taken > 0
      value = arguments[at + 1]
    end

    case apply(options, word, value)
      Applied.Changed(changed) -> options = changed
      Applied.Refused(message) -> return Parsed.Answer(Reply.failed(2, "agentica: #{message}\n"))
    end

    at += 1 + taken
  end

  Parsed.Ready(options)
end

private

# The options that are given once at most, with the number of values each takes; --steps may repeat.
ONCE = {
  "--version": 0, "--deny-run": 0, "--deny-net": 0, "--deny-fs": 0, "--deny-env": 0, "--deny-native": 0,
  "--sandbox": 0, "--max-steps": 1, "--max-heap": 1, "--max-depth": 1, "--seed": 1, "--flush-timeout": 1,
  "--schedulers": 1, "--jit": 1, "--dump": 0, "--dump-ir": 0, "--ai": 0, "--json": 0, "--no-cache": 0, "--coverage": 1,
  "--guest": 1,
}
JIT_MODES: Set[String] = Set.new(["off", "on", "always"])
AOT_WORDS: Set[String] = Set.new(["--aot=off", "--aot=on"])
AOT_FORMS = "--aot is written --aot=off or --aot=on"
DIGITS = "0123456789"
HEAP_UNITS = "KMGkmg"
HEAP_UNIT_BYTES = {"K": 1024, "M": 1_048_576, "G": 1_073_741_824}
# The limits of the VM (vm/launch.c), checked here too because `build` fixes the options without starting it.
MAX_HEAP = 1_099_511_627_776
MAX_FLUSH_TIMEOUT_MS = 86_400_000
# The native policy flags, alone (every module) or with `=NAME,...`.
NATIVE_FLAGS = ["--native-build", "--native-prebuilt-only"]

# What applying one option gave: the options, or why it was refused (exit code 2).
enum Applied
  Changed(Options)
  Refused(String)
end

# The native policy flag that `word` is, or "".
def native_flag(word: String) -> String
  for flag in NATIVE_FLAGS
    return flag if word == flag or word.start_with?("#{flag}=")
  end

  ""
end

# `--native-build` is every module ("all"), `--native-build=a,b` the modules a and b; the names are checked with the
# policy (cli_run.agc).
def native(options: Options, flag: String, word: String) -> Applied
  value = "all"
  if word != flag
    value = word.slice(flag.length + 1, word.length - flag.length - 1)
    return Applied.Refused("#{flag}= needs module names, such as #{flag}=db_sqlite") if value == "" or value == "all"
  end

  return Applied.Changed(options.with(native_build: value)) if flag == "--native-build"

  Applied.Changed(options.with(native_prebuilt_only: value))
end

def mistake(message: String) -> Parsed = Parsed.Answer(Reply.failed(1, "agentica: #{message}\n"))

def option?(word: String) -> Bool = word.length > 1 and (word.start_with?("-") or word.start_with?("+"))

# How many values an option takes, or -1 when it is not one.
def values(word: String) -> Int
  return 1 if word == "--steps"

  found = ONCE.get(word)
  return found.unwrap! if found.some?

  -1
end

def apply(options: Options, word: String, value: String) -> Applied
  # The --deny-* flags and --sandbox go to the VM as they are, which applies them (vm/launch.c).
  if word.start_with?("--deny-") or word == "--sandbox"
    return Applied.Changed(options.with(deny: options.deny.push(word)))
  end

  case word
    "--dump" -> Applied.Changed(options.with(dump: true))
    "--dump-ir" -> Applied.Changed(options.with(dump_ir: true))
    "--no-cache" -> Applied.Changed(options.with(no_cache: true))
    "--ai" -> Applied.Changed(options.with(style: "ai"))
    "--json" -> Applied.Changed(options.with(style: "json"))
    "--steps" -> Applied.Changed(options.with(steps: options.steps.push(value)))
    "--max-steps" -> max_steps(options, value)
    "--max-heap" -> max_heap(options, value)
    "--max-depth" -> max_depth(options, value)
    "--seed" -> seed(options, value)
    "--schedulers" -> schedulers(options, value)
    "--jit" -> jit(options, value)
    "--coverage" -> coverage(options, value)
    "--guest" -> guest(options, value)
    _ -> flush_timeout(options, value)
  end
end

def max_steps(options: Options, value: String) -> Applied
  digits = without_leading_zeros(value)
  return Applied.Refused("--max-steps needs a positive integer") if !digits?(value) or digits == "0"

  Applied.Changed(options.with(max_steps: digits))
end

# The size goes to the VM as typed, which reads it (vm/launch.c): digits, then K, M or G at most.
def max_heap(options: Options, value: String) -> Applied
  digits = value
  unit = 1
  if value.length > 1 and HEAP_UNITS.include?(value.slice(value.length - 1, 1))
    digits = value.slice(0, value.length - 1)
    unit = HEAP_UNIT_BYTES[value.slice(value.length - 1, 1).upcase]
  end

  number = without_leading_zeros(digits)
  if !digits?(digits) or number == "0" or number.length > 13 or number.to_i! > MAX_HEAP / unit
    return Applied.Refused("--max-heap needs a size in bytes, such as 268435456 or 256M (K, M or G), up to 1024G")
  end

  Applied.Changed(options.with(max_heap: value))
end

def max_depth(options: Options, value: String) -> Applied
  digits = without_leading_zeros(value)
  if !digits?(value) or digits == "0" or digits.length > 7 or digits.to_i! > 1_000_000
    return Applied.Refused("--max-depth needs an integer from 1 to 1000000")
  end

  Applied.Changed(options.with(max_depth: digits))
end

def seed(options: Options, value: String) -> Applied
  digits = without_leading_zeros(value)
  if !digits?(value) or digits.length > 10 or digits.to_i! > 2_147_483_647
    return Applied.Refused("--seed needs an integer from 0 to 2147483647")
  end

  Applied.Changed(options.with(seed: digits))
end

def schedulers(options: Options, value: String) -> Applied
  digits = without_leading_zeros(value)
  if !digits?(value) or digits.length > 4 or digits.to_i! < 1 or digits.to_i! > 1024
    return Applied.Refused("--schedulers needs an integer from 1 to 1024")
  end

  Applied.Changed(options.with(schedulers: digits))
end

def jit(options: Options, value: String) -> Applied
  return Applied.Refused("--jit needs off, on or always") if !JIT_MODES.include?(value)

  Applied.Changed(options.with(jit: value))
end

# The file that the run writes the LCOV of its lines to (vm/cover.c); the VM opens it, relative to the working folder.
def coverage(options: Options, value: String) -> Applied
  return Applied.Refused("--coverage needs a file name") if value == ""

  Applied.Changed(options.with(coverage: value))
end

# The milliseconds that a `--guest` child may take. The VM applies them, and reads only the first words
# (vm/agentica.c), so `parse` refuses the option in another place.
def guest(options: Options, value: String) -> Applied
  return Applied.Refused("--guest needs milliseconds") if !digits?(value) or value.length > 12

  Applied.Changed(options.with(guest: value))
end

# The flag passes the text as it was typed (a leading zero stays).
def flush_timeout(options: Options, value: String) -> Applied
  return Applied.Refused("--flush-timeout needs a non-negative integer") if !digits?(value)

  digits = without_leading_zeros(value)
  if digits.length > 8 or digits.to_i! > MAX_FLUSH_TIMEOUT_MS
    return Applied.Refused("--flush-timeout needs an integer from 0 to #{MAX_FLUSH_TIMEOUT_MS}")
  end

  Applied.Changed(options.with(flush_timeout: value))
end

# Not empty, and only the digits 0 to 9.
def digits?(text: String) -> Bool
  return false if text.length == 0

  for character in text.split("")
    return false if !DIGITS.include?(character)
  end

  true
end

# The number as `agentica` prints it: no leading zeros, and "0" for zero.
def without_leading_zeros(text: String) -> String
  at = 0
  while at < text.length - 1 and text.slice(at, 1) == "0"
    at += 1
  end

  text.slice(at, text.length - at)
end
