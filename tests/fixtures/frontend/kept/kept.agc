import Cache from "../../../../compiler/analysis/cache"
import Front from "../../../../compiler/analysis/front"
import Kept from "../../../../compiler/app/kept_build"
import Pipeline from "../../../../compiler/app/pipeline"
import Host from "../../../../compiler/io/host"
import NativeWorkspace from "../../../../compiler/io/native_workspace"
import Env from "../../../../compiler/modules/link_env"
import Modules from "../../../../compiler/modules/modules"
import Workspace from "../../../../compiler/modules/workspace"

# The entries of the check cache, by key.
CHECKED: ATS[String, String] = ATS.new()

struct Built
  result: Pipeline.Compiled
  entries: Map[String, Bytes] = {}
  taken: Int = 0
  whole: String = ""
end

# `STDLIB` reads lines `KIND ROOT` and compiles each root with the entries that the lines before left, and then with
# none. It prints `same`, `rejected CODE` or `ANOTHER` and both answers, how many files came from an entry, and why the
# program was compiled whole. A check with the entries that the compile left in the check cache must say what one
# without them says, or the answer is `ANOTHER CHECK`. KIND is `test` for a test file, `time` to print the milliseconds
# in place of the comparison, and `run` for any other. Some change the entries first: `drop` forgets them, `forget`
# forgets those of the check cache, `cut` takes the end off each, and `swap` gives each file that of the next one.
# Under a right digest, `forge` names a file that no program has, and `loop` has the constant MOST read itself,
# and `alien` names a type that no program has.
def main() -> Void
  settings = Env.settings(NativeWorkspace.workspace(), System.args()[0], Host.process_env()).with(version: "1")
  cache = Workspace.CheckCache(
    on: true,
    read: ->(key: String) { CHECKED.get(key) },
    write: ->(key: String, text: String) { kept?(key, text) },
  )

  cached = settings.with(workspace: settings.workspace.with(check_cache: cache))
  entries: Map[String, Bytes] = {}
  while true
    line = IO.gets
    break if !line.ok?

    words = line.unwrap!.strip.split(" ")
    given = changed(words[0], entries)

    start = Time.monotonic_ns()
    built = compile(words[1], cached.with(test_file: words[0] == "test"), given)
    for key in built.entries.keys
      entries = entries.put(key, built.entries[key])
    end

    answer = "#{(Time.monotonic_ns() - start) / 1_000_000}"
    if words[0] != "time"
      plain = settings.with(test_file: words[0] == "test")
      answer = compared(built.result, Pipeline.compile(words[1], plain))
      if checked(words[1], cached.with(test_file: plain.test_file)) != checked(words[1], plain)
        answer = "ANOTHER CHECK"
      end
    end

    puts("#{answer} taken=#{built.taken} whole=#{built.whole}")
  end
end

def compile(path: String, settings: Env.Settings, given: Map[String, Bytes]) -> Built
  entries = Kept.Entries(compiler: "one", has: ->(key) { given.has_key?(key) }, read: ->(key) { ok(given[key]) })
  case Kept.compile(path, settings, entries, Modules.no_parses()).compiled
    Kept.Compiled.Program(built) ->
      result = Pipeline.Compiled.Bytes(built.bytes, "")
      Built(result: result, entries: built.entries, taken: built.taken.size)
    Kept.Compiled.Rejected(problem, taken) -> Built(result: Pipeline.Compiled.Rejected(problem), taken: taken)
    Kept.Compiled.Whole(reason, _) -> Built(result: Pipeline.compile(path, settings), whole: reason)
  end
end

def checked(path: String, settings: Env.Settings) -> String
  case Front.query_checked(Cache.empty(), path, settings)
    Front.Outcome.Rejected(problem) -> problem.inspect
    Front.Outcome.Done(_) -> "ok"
  end
end

def changed(kind: String, entries: Map[String, Bytes]) -> Map[String, Bytes]
  if kind == "forget"
    CHECKED.clear
  end

  keys = entries.keys
  found: Map[String, Bytes] = {}
  for at in 0...keys.size
    data = entries[keys[at]]
    case kind
      "drop" -> next
      "cut" -> found = found.put(keys[at], data.take(data.length - 1))
      "swap" -> found = found.put(keys[at], entries[keys[(at + 1) % keys.size]])
      "forge" -> found = found.put(keys[at], forged(data, "\"files\":[\"", "\"files\":[\"no"))
      "alien" -> found = found.put(keys[at], forged(data, "::Shade\"", "::Shadow\""))
      "loop" ->
        name = "\"#{keys[at]}::MOST\""
        found = found.put(keys[at], forged(data, "#{name},\"reads\":[]", "#{name},\"reads\":[#{name}]"))
      _ -> found = found.put(keys[at], data)
    end
  end

  found
end

def forged(data: Bytes, part: String, other: String) -> Bytes
  second = data.index(10, data.index(10, 0).unwrap! + 1).unwrap!
  third = data.index(10, second + 1).unwrap!
  sizes = data.slice(second + 1, third - second - 1).scrub.split(" ")
  body = data.drop(third + 1)
  size = sizes[1].to_i!
  facts = body.take(size).scrub.replace(part, other).bytes
  body = facts + body.drop(size)
  line = "sizes #{facts.length} #{sizes[2]} #{sizes[3]} #{OpenSSL.Digest.sha256_hexdigest(body)}\n"
  data.take(second + 1) + line.bytes + body
end

def kept?(key: String, text: String) -> Bool
  CHECKED.put(key, text)
  true
end

def compared(found: Pipeline.Compiled, whole: Pipeline.Compiled) -> String
  return "ANOTHER #{shown(found)} WHOLE #{shown(whole)}" if found != whole

  case whole
    Pipeline.Compiled.Bytes(_, _) -> "same"
    Pipeline.Compiled.Rejected(problem) -> "rejected #{problem.code}"
  end
end

def shown(built: Pipeline.Compiled) -> String
  case built
    Pipeline.Compiled.Bytes(bytes, _) -> "bytes #{bytes.length} #{OpenSSL.Digest.sha256_hexdigest(bytes)}"
    Pipeline.Compiled.Rejected(problem) -> "#{problem.inspect.split("\n").join(" ")}"
  end
end
