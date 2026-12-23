## The arguments of the BDD driver.
##
## `agentica test` (cli.agc, which calls the driver in its own process) gives the driver `DRIVER_OPTIONS -- ARGUMENTS`.
## The driver options say what only the front end knows: `--vm PATH` (the binary, which the driver starts as `agentica
## run` for the runner and the tests), `--version V` (the Agentica version the programs it compiles are written for),
## `--agentica WORD` (once for each word of the command that runs `agentica`), `--style plain|ai|json`,
## `--cores N` (how many CPU cores the run may use) and `--seed N`. ARGUMENTS are the words the user wrote after
## `test`: paths, `--steps FILE`, `--only TEXT`, `--tags EXPR`, `--jobs N`, `--max-steps N|unlimited`,
## `--max-heap SIZE`, `--max-depth N`, `--test-timeout-ms N`, `--format NAME`, `--timing`, `--coverage`, `--isolate`,
## `--json`, `--ai`, `--no-cache`, the `--deny-*` flags and `--sandbox` (cli.agc adds the ones in front of `test`).

import Tags from "std/bdd/tags"

## Everything a run needs.
struct Options
  vm: String
  version: String
  agentica: List[String]
  style: String
  seeded: Bool
  seed: Int
  test_timeout_ms: Int
  only: String
  tags: String
  jobs: Int
  # The steps for each test of a file (for each step of a scenario), or 0 for no limit. 1,000,000 without --max-steps.
  max_steps: Int
  # The --max-heap and --max-depth words, for the VMs that run the user's code.
  limits: List[String]
  steps: List[String]
  paths: List[String]
  deny: List[String]
  no_cache: Bool
  timing: Bool
  coverage: Bool
  isolate: Bool
  # The text report: "documentation" (a line for each test), "progress" (a character for each) or "failures".
  format: String
end

## What the arguments are: options to run with; a usage error of the user (RUNTIME-BDD-USAGE, with the options read so
## far, which say how to report it); or a mistake in the driver options, which is a bug of the caller.
enum Parsed
  Ready(Options)
  Usage(String, Options)
  Broken(String)
end

## Reads the arguments.
def parse(arguments: List[String]) -> Parsed
  options = Options(
    vm: "",
    version: "",
    agentica: [],
    style: "plain",
    seeded: false,
    seed: 0,
    test_timeout_ms: 30_000,
    only: "",
    tags: "",
    jobs: 1,
    max_steps: 1_000_000,
    limits: [],
    steps: [],
    paths: [],
    deny: [],
    no_cache: false,
    timing: false,
    coverage: false,
    isolate: false,
    format: "documentation",
  )

  at = 0
  while at < arguments.size and arguments[at] != "--"
    word = arguments[at]
    if at + 1 >= arguments.size
      return Parsed.Broken("#{word} needs a value")
    else
      options = option(options, word, arguments[at + 1])
      at += 2
    end
  end

  return Parsed.Broken("the driver options end with --") if at >= arguments.size

  if options.vm == "" or options.version == "" or options.agentica.size == 0
    return Parsed.Broken("--vm, --version and --agentica are required")
  end

  user_arguments(options, arguments.drop(at + 1))
end

private

# The names of --format.
FORMATS = ["documentation", "progress", "failures"]

# The most test files that run at once: the `limit` of `Task.map` takes 1 to 1024.
MAX_JOBS = 1024

# The most test files that run at once without --jobs, on a machine with that many cores or more.
DEFAULT_JOBS = 4

# The most --test-timeout-ms takes: a day.
MAX_TEST_TIMEOUT_MS = 86_400_000

# The most --max-steps takes: a file's budget is that number times its tests, which stays far from the 64-bit limit.
MAX_STEPS = 1_000_000_000_000

# The options that take the next word as their value.
VALUED = [
  "--steps", "--only", "--tags", "--jobs", "--max-steps", "--max-heap", "--max-depth", "--test-timeout-ms", "--format",
]

# The most --max-depth takes, as in vm/launch.c.
MAX_DEPTH = 1_000_000

# The most --max-heap takes, 1024G, and the bytes of its units, as in vm/value.c.
MAX_HEAP = 1_099_511_627_776
HEAP_UNITS = {"K": 1024, "k": 1024, "M": 1_048_576, "m": 1_048_576, "G": 1_073_741_824, "g": 1_073_741_824}

# The flags that the VMs of the user's code get (the test files, the step program and the programs it starts), never
# the runner. A flag given twice counts once.
DENY = Set.new(["--deny-run", "--deny-net", "--deny-fs", "--deny-env", "--deny-native", "--sandbox"])

# One driver option with its value. An unknown name or a bad number leaves the options as they are, and the checks of
# parse find what is missing.
def option(options: Options, name: String, value: String) -> Options
  case name
    "--vm" -> options.with(vm: value)
    "--version" -> options.with(version: value)
    "--agentica" -> options.with(agentica: options.agentica.push(value))
    "--style" -> options.with(style: value)
    "--cores" -> options.with(jobs: default_jobs(value.to_i.unwrap_or(1)))
    "--seed" -> options.with(seeded: true, seed: value.to_i.unwrap_or(0))
    _ -> options
  end
end

def default_jobs(cores: Int) -> Int
  return 1 if cores < 1
  return DEFAULT_JOBS if cores > DEFAULT_JOBS

  cores
end

# VALUE as a whole number from 1 to MOST, or 0 when it is not one.
def whole_from_1(value: String, most: Int) -> Int
  parsed = value.to_i
  return 0 if !parsed.ok? or parsed.unwrap! < 1 or parsed.unwrap! > most

  parsed.unwrap!
end

# Whether VALUE is a size --max-heap takes: digits, then K, M or G at most, from 1 byte to 1024G.
def heap_size?(value: String) -> Bool
  return false if value == ""

  unit = HEAP_UNITS.get(value.slice(value.length - 1, 1))
  digits = value
  if unit.some?
    digits = value.slice(0, value.length - 1)
  end

  return false if digits == "" or !digits.split("").all? do |c| "0123456789".include?(c) end

  whole_from_1(digits, MAX_HEAP / unit.unwrap_or(1)) > 0
end

# The steps of a --max-steps value: digits (leading zeros allowed) of at least 1, clamped to MAX_STEPS as the VM clamps
# a number it cannot hold; 0 for `unlimited`; -1 for anything else.
def steps_of(value: String) -> Int
  return 0 if value == "unlimited"
  return -1 if value == "" or !value.split("").all? do |c| "0123456789".include?(c) end

  parsed = value.to_i
  return MAX_STEPS if !parsed.ok?
  return -1 if parsed.unwrap! < 1
  return MAX_STEPS if parsed.unwrap! > MAX_STEPS

  parsed.unwrap!
end

# The words of the user. The last --json or --ai decides the style of every report, usage errors included, so they are
# looked for first, in all the words (a value such as `--only --json` counts too, as it always did).
def user_arguments(options: Options, words: List[String]) -> Parsed
  shown = options
  for word in words
    if word == "--json"
      shown = shown.with(style: "json")
    elsif word == "--ai"
      shown = shown.with(style: "ai")
    end
  end

  jobs_seen = false
  steps_seen = false
  timeout_seen = false
  format_seen = false
  at = 0
  while at < words.size
    word = words[at]
    if VALUED.include?(word)
      return Parsed.Usage("option needs a value", shown) if at + 1 >= words.size

      value = words[at + 1]
      if word == "--steps"
        shown = shown.with(steps: shown.steps.push(value))
      elsif word == "--tags"
        return Parsed.Usage("one --tags EXPR", shown) if shown.tags != ""

        checked = Tags.compile(value)
        if !checked.ok?
          return Parsed.Usage("invalid --tags: #{checked.message}", shown)
        elsif !Tags.filters?(checked.unwrap!)
          # Only white space, which `compile` splits on, including the Unicode spaces that `strip` keeps.
          return Parsed.Usage("--tags needs a non-empty EXPR", shown)
        end

        shown = shown.with(tags: value)
      elsif word == "--jobs"
        return Parsed.Usage("one --jobs N", shown) if jobs_seen

        jobs = whole_from_1(value, MAX_JOBS)
        return Parsed.Usage("--jobs needs a whole number from 1 to #{MAX_JOBS}", shown) if jobs < 1

        jobs_seen = true
        shown = shown.with(jobs: jobs)
      elsif word == "--max-steps"
        return Parsed.Usage("one --max-steps N", shown) if steps_seen

        limit = steps_of(value)
        return Parsed.Usage("--max-steps needs a positive integer or unlimited", shown) if limit < 0

        steps_seen = true
        shown = shown.with(max_steps: limit)
      elsif word == "--max-heap" or word == "--max-depth"
        return Parsed.Usage("one #{word} value", shown) if shown.limits.include?(word)

        limit = value
        if word == "--max-depth"
          depth = whole_from_1(value, MAX_DEPTH)
          return Parsed.Usage("--max-depth needs a whole number from 1 to #{MAX_DEPTH}", shown) if depth < 1

          limit = depth.to_s
        elsif !heap_size?(value)
          return Parsed.Usage("--max-heap needs a size in bytes, or with K, M or G, up to 1024G", shown)
        end

        shown = shown.with(limits: shown.limits.concat([word, limit]))
      elsif word == "--format"
        return Parsed.Usage("one --format NAME", shown) if format_seen
        return Parsed.Usage("--format needs progress, failures or documentation", shown) if !FORMATS.include?(value)

        format_seen = true
        shown = shown.with(format: value)
      elsif word == "--test-timeout-ms"
        return Parsed.Usage("one --test-timeout-ms N", shown) if timeout_seen

        limit = whole_from_1(value, MAX_TEST_TIMEOUT_MS)
        if limit < 1
          return Parsed.Usage("--test-timeout-ms needs a whole number from 1 to #{MAX_TEST_TIMEOUT_MS}", shown)
        end

        timeout_seen = true
        shown = shown.with(test_timeout_ms: limit)
      elsif shown.only != ""
        return Parsed.Usage("one --only TEXT", shown)
      elsif value == ""
        return Parsed.Usage("--only needs a non-empty TEXT", shown)
      else
        shown = shown.with(only: value)
      end

      at += 2
    elsif word == "--json" or word == "--ai"
      at += 1
    elsif word == "--no-cache"
      shown = shown.with(no_cache: true)
      at += 1
    elsif word == "--timing"
      shown = shown.with(timing: true)
      at += 1
    elsif word == "--coverage"
      shown = shown.with(coverage: true)
      at += 1
    elsif word == "--isolate"
      shown = shown.with(isolate: true)
      at += 1
    elsif DENY.include?(word)
      shown = shown.with(deny: shown.deny.push(word).uniq)
      at += 1
    elsif word.start_with?("--")
      return Parsed.Usage("unknown option #{word}", shown)
    else
      shown = shown.with(paths: shown.paths.push(word))
      at += 1
    end
  end

  Parsed.Ready(shown)
end
