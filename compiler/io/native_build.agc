## Builds native modules from their C sources, over the pure rules of packages/native_build.agc: the Workspace
## builder of the commands that run or write a program (app/ turns it on). The user-facing rules (the compiler, the
## flags, the build key and the `native-build/<key>/` layout, PKG-NATIVE-BUILD and PKG-NATIVE-UNBUILT) are in
## docs/grammar/05b-modules.md.
##
## The arguments of NativeBuild.arguments go to Process.spawn_captured as a list, with no shell. agentica_native.h
## comes from this binary, so a module always builds against the API that loads it. A fetched package (`pinned`) is
## compiled from a copy instead: the bytes the request carries (checked against its lock row by the core) are written
## to `package/` in the private folder of the build, which is the working folder and holds the sources, and the copy
## is removed before the entry is put in place.
##
## An entry is made in a new private folder beside the others, then renamed into place in one no-replace step, so a
## reader never sees half an entry and two builds of one key keep the first. A run that finds no entry takes the lock
## of the key (`<key>.lock` beside it, File.try_lock) and looks again, so parallel first runs build once. The library
## is code the run loads, so the `native-build` folder and an entry are used only when they are this user's and
## writable by no one else (cache_files.agc, private_kind; on Windows only their kind is checked), the library is a
## regular file in the entry, and the receipt matches: anything else is PKG-NATIVE-BUILD, never a silent rebuild over
## it. Temporary folders that a run left (it died during a build) are removed once an hour old.
##
## Before a build, the builder looks for the module's prebuilt file in the cache (io/native_prebuilt.agc, lookup),
## unless the policy builds the module: the command line, then the environment (Settings.native_policy), then the
## project's `[native_policy]` (the request's mode). A verified prebuilt file is used as it is, and no compiler starts.
## A prebuilt-only module without one is PKG-NATIVE-BUILD (Unbuilt when optional), with no compiler started either. A
## build that fails when `install` would have downloaded a prebuilt file says so in its help.
##
## For an optional module the builder hands the warning to `warned` (app/ prints it in the form the options ask for)
## and returns Unbuilt. The quiet builder (for `--json` and `--ai`) prints nothing. A builder keeps what it built or
## failed for the rest of the run (an ATS table), so a module that many files use is built, and reported, once. Under
## a --deny-* flag or --sandbox, where the VM refuses native code, nothing is built: `compile` gets the `refusing`
## builder, the others none (app/).

import Diag from "../diagnostics/diagnostic"
import Paths from "../modules/import_path"
import Failure from "../modules/link_failure"
import Workspace from "../modules/workspace"
import NativeBuild from "../packages/native_build"
import NativePrebuilt from "../packages/native_prebuilt"
import CacheFiles from "cache_files"
import Prebuilt from "native_prebuilt"

## What the #error of vm/agentica_aot.h says when the compiler may use more than the oldest processor has.
ABOVE_OLDEST = "more than the oldest processor"

## A builder for one run: it builds a request, or finds it built, the first time it is asked, and gives the same
## answer for the same library afterwards. `noted` prints on stderr what the compiler says and the path of a new build;
## without it (`--json`, `--ai`) nothing is printed, so stderr holds the diagnostic alone. `warned` gets the packed
## PKG-NATIVE-UNBUILT warning of an optional module that was not built, once a run. `policy` is the native policy of
## the command line and the environment (Settings.native_policy), which goes before the request's.
def builder(noted: Bool, warned: Fn[String, Void], policy: String) -> Fn[Workspace.BuildRequest, Workspace.Built]
  memo: ATS[String, String] = ATS.new()
  layers = NativePrebuilt.layers_of(policy)
  ->(request) { remembered(memo, with_mode(request, layers), noted, warned) }
end

## The library of the kernels in the C text `c` (compiler/aot), under `aot-build/<key>/` by the rules of a native
## module: the same compiler words, lock, private folder and receipt. An entry that is not trusted is built again, and
## one that no build took for a month is removed. An error says why there is no library, with what the compiler said.
## `built` gets the path of a new one. `memo` is what one process keeps between programs: why a compiler could not
## start or answer, so that it is not asked again, and that the old entries are already removed. With `oldest` the
## library runs on every processor of this system and kind, and CC words that ask for more are an error with
## ABOVE_OLDEST.
def kernels(
  c: String,
  system: String,
  cache_root: String,
  memo: ATS[String, String],
  oldest: Bool,
  built: Fn[String, Void],
) -> Result[String]
  known = ATS.get(memo, "")
  return error(Failure.unpack_failure(known.unwrap!).diagnostic.message) if known.ok?

  return error("CC asks for #{ABOVE_OLDEST} has") if oldest and assembles_avx?(CacheFiles.compiler_words(system))

  sources = NativeBuild.Build(sources: ["kernels.c"], defines: [], libs: [])
  asked = NativeBuild.request("kernels", sources, ".", system, "kernels.c", cache_root, "kernels", false)
  recipe = Recipe(
    folder: "aot-build",
    header: "internal/native/agentica_aot.h",
    arguments: ->(request, include, output, target) {
      options = kernel_options(system, target, oldest)
      options.flags.concat(NativeBuild.arguments(request.with(libs: options.libs), include, output))
    },
    keyed: ->(target) {
      options = kernel_options(system, target, oldest)
      ["flags #{options.flags.join(" ")}", "libs #{options.libs.join(" ")}"]
    },
    built: built,
    unanswered: ->(reason) { ATS.put(memo, "", reason) },
    limit_ms: KERNEL_TIMEOUT_MS,
    rebuilds: true,
  )

  made = make(recipe, asked.with(files: asked.sources, contents: [c.bytes]), false)
  if made.ok?
    # Once, and after this library has the time of now.
    if !ATS.get(memo, "swept").ok?
      ATS.put(memo, "swept", "")
      CacheFiles.sweep_unused(Paths.join(cache_root, recipe.folder))
    end

    return made
  end

  error(Failure.unpack_failure(made.message).diagnostic.message)
end

## The builder of `compile` under `flag` (a --deny-* flag or --sandbox), whose program may not open native code: it
## starts no compiler and fails at the build table, so nothing names a module that was not built.
def refusing(flag: String) -> Fn[Workspace.BuildRequest, Workspace.Built] = ->(request) { refused(request, flag) }

private

# The folder of the package cache that holds the builds of native modules, and the names inside an entry.
BUILD_FOLDER = "native-build"
# What the C of kernels needs besides the flags of a module: the results of the bytecode, with no contracted
# arithmetic.
KERNEL_FLAGS = ["-ffp-contract=off"]
# A library whose code runs at any address: it takes nothing of the C library (vm/agentica_aot.h).
BARE_FLAGS = ["-ffreestanding", "-fno-stack-protector", "-nostdlib"]
INCLUDE_FOLDER = "include"
# The folder of the private build folder that holds the copy of a fetched package.
COPY_FOLDER = "package"
# The std/ source name of the header the binary carries for a module (vm/tools/gen-embedded.sh).
HEADER = "internal/native/agentica_native.h"
# Deadlines, in milliseconds: the start of a compiler, a question to it, a whole build, and file work.
START_TIMEOUT_MS = 10_000
QUERY_TIMEOUT_MS = 30_000
BUILD_TIMEOUT_MS = 600_000
# The C of kernels only makes a program faster, so its build is given up much sooner.
KERNEL_TIMEOUT_MS = 60_000
FILE_TIMEOUT_MS = 30_000
LOCK_PAUSE_MS = 50
TEMP_TRIES = 5
# The most characters of the compiler's standard error that a quiet failure keeps (its start, where the first error
# is).
MAX_SHOWN = 8000
# The variables that change which headers and libraries the compiler finds; their values are in the key.
SEARCH_VARIABLES = ["CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "LIBRARY_PATH"]

# How one kind of build differs: its folder in the package cache, the header of the binary that it compiles against,
# the compiler's arguments (of the request, the include folder, the output and the compiler's target) and the lines
# that they add to the key, what hears of a new library and of a compiler that could not answer, how long a build may
# take, and whether the entries are of C that this program wrote: then one that is not trusted is built again, and an
# unused one removed. An entry of the files of a package is refused.
struct Recipe
  folder: String
  header: String
  arguments: Fn[Workspace.BuildRequest, String, String, String, List[String]]
  keyed: Fn[String, List[String]]
  built: Fn[String, Void]
  unanswered: Fn[String, Void]
  limit_ms: Int
  rebuilds: Bool
end

# What the compiler of a target gets for the C of kernels besides the arguments of a module.
struct KernelOptions
  flags: List[String]
  libs: List[String]
end

# What one run of the compiler gave.
struct Ran
  status: Int
  stdout: String
  stderr: String
end

def refused(request: Workspace.BuildRequest, flag: String) -> Workspace.Built
  message = "#{flag} refuses native code, so the module is not built"
  Workspace.Built.Failed(fail(request, message, "run without #{flag} to build and use the module"))
end

# The answer kept for the library (`L` and its path, `F` and the packed failure, or `U` and the reason an optional
# module was not built), else a build. The warning of an optional module is given here, so once a run.
def remembered(
  memo: ATS[String, String],
  request: Workspace.BuildRequest,
  noted: Bool,
  warned: Fn[String, Void],
) -> Workspace.Built
  name = [request.file, request.key, request.root, request.system].join("\n")
  kept = ATS.get(memo, name)
  return answer(kept.unwrap!) if kept.ok?

  text = ""
  case attempt(request, noted)
    ok(path) -> text = "L#{path}"
    error(packed) ->
      text = "F#{packed}"
      if request.optional
        reason = Failure.unpack_failure("#{packed}").diagnostic.message
        text = "U#{reason}"
        message = "native module #{request.library} not built: #{reason}; the package runs without it"
        help = "install a C compiler or fix the module, then run again to build it"
        if request.mode == NativePrebuilt.MODE_PREBUILT_ONLY
          help = "run `agentica install` to download its prebuilt file, or take it out of the prebuilt-only policy"
        end

        warned.call(Failure.fail_key(request.file, request.key, "PKG-NATIVE-UNBUILT", message, Failure.hint(help)))
      end
  end

  ATS.put(memo, name, text)
  answer(text)
end

def answer(text: String) -> Workspace.Built
  rest = text.slice(1, text.length - 1)
  if text.start_with?("L")
    return Workspace.Built.Library(rest)
  elsif text.start_with?("U")
    return Workspace.Built.Unbuilt(rest)
  end

  Workspace.Built.Failed(rest)
end

# The request with the way the command line or the environment sends its module, when they name it.
def with_mode(request: Workspace.BuildRequest, layers: List[NativePrebuilt.Policy]) -> Workspace.BuildRequest
  mode = NativePrebuilt.mode_in(layers, request.library)
  return request if mode == ""

  request.with(mode: mode)
end

# The prebuilt library when there is one to use, else a build: never for a prebuilt-only module.
def attempt(request: Workspace.BuildRequest, noted: Bool) -> Result[String]
  downloadable = false
  if request.mode != NativePrebuilt.MODE_BUILD
    case Prebuilt.lookup(request)
      Prebuilt.Lookup.Found(path) -> return ok(path)
      Prebuilt.Lookup.Broken(packed) -> return error(packed)
      Prebuilt.Lookup.Missing(reason, can) ->
        if request.mode == NativePrebuilt.MODE_PREBUILT_ONLY
          message = "#{request.library} is prebuilt-only and has no prebuilt file to use: #{reason}"
          help = "take #{request.library} out of the prebuilt-only policy to build it from source"
          if can
            help = "run `agentica install` to download its prebuilt file, or #{help}"
          end

          return error(fail(request, message, help))
        end

        downloadable = can
    end
  end

  built = make(module_recipe(request, noted), request, noted)
  return built if built.ok? or !downloadable

  error(Failure.add_help(built.message, "or run `agentica install` to download its prebuilt file"))
end

def module_recipe(request: Workspace.BuildRequest, noted: Bool) -> Recipe
  Recipe(
    folder: BUILD_FOLDER,
    header: HEADER,
    arguments: ->(source, include, output, _target) { NativeBuild.arguments(source, include, output) },
    keyed: ->(_target) { [] },
    built: ->(library) {
      if noted
        IO.warn("built native #{request.library}: #{library}")
      end
    },
    unanswered: ->(_reason) { return },
    limit_ms: BUILD_TIMEOUT_MS,
    rebuilds: false,
  )
end

def kernel_options(system: String, target: String, oldest: Bool) -> KernelOptions
  flags = KERNEL_FLAGS
  if oldest
    flags = flags.concat(oldest_flags(system, target))
  end

  bare = flags.concat(BARE_FLAGS)
  if system == "windows"
    # Only gcc is known to link a DLL on its own, with the check of large frames of libgcc.
    return KernelOptions(flags: flags, libs: []) if !target.end_with?("mingw32")

    if oldest
      # GNU ld writes the time in the table of exports, and the same input must give the same file.
      bare = bare.push("-Wl,--no-insert-timestamp")
    end

    return KernelOptions(flags: bare, libs: ["gcc"])
  elsif system == "macos"
    # Apple's linker asks for its name, and nothing is used from it.
    return KernelOptions(flags: bare, libs: ["System"])
  end

  if oldest
    # The id is in the image and hashes the debug data of -g, which has the paths of the build.
    bare = bare.push("-Wl,--build-id=none")
  end

  KernelOptions(flags: bare, libs: [])
end

# Whether a word of CC makes GNU as write SSE as AVX (-msse2avx), which no macro says and -march does not undo. The
# assembler also takes the start of the option, down to -msse2, which for the compiler is only SSE2.
def assembles_avx?(words: List[String]) -> Bool
  for at in 0...words.size
    word = words[at]
    return true if word.include?("msse2avx")

    assembler = word.start_with?("-Wa,") or (at > 0 and words[at - 1] == "-Xassembler")
    return true if assembler and word.include?("-msse2")
  end

  false
end

# They come after the words of CC, so they undo its -march=native; the macro stops the build on what they do not undo,
# as -mavx2. The default of a compiler for Apple ARM is the M1, the oldest one.
def oldest_flags(system: String, target: String) -> List[String]
  guard = "-DAGC_AOT_OLDEST"
  if target.start_with?("x86_64")
    return [guard, "-march=x86-64", "-mtune=generic"]
  elsif system == "linux" and target.start_with?("aarch64")
    return [guard, "-march=armv8-a"]
  end

  [guard]
end

def make(recipe: Recipe, request: Workspace.BuildRequest, noted: Bool) -> Result[String]
  if request.cache_root == ""
    return error(fail(request, "there is no place for the build cache", "set HOME or XDG_CACHE_HOME"))
  end

  compiler = CacheFiles.compiler_words(request.system)
  asked = identity(request, compiler)
  if !asked.ok?
    recipe.unanswered.call(asked.message)
    return error(asked.message)
  end

  version = asked.unwrap![0]
  target = asked.unwrap![1]
  header = try header_text(request, recipe.header)
  digests = try key_digests(request)
  lines = [
    NativeBuild.key_text(request, digests),
    "compiler #{compiler.join(" ")}",
    "version #{version}",
    "target #{target}",
    "header #{OpenSSL.Digest.sha256_hexdigest(header.bytes)}",
  ]

  key = lines.concat(recipe.keyed.call(target)).concat(search_lines()).join("\n")

  base = Paths.join(request.cache_root, recipe.folder)
  user = try private_base(request, base)
  CacheFiles.sweep_folders(base)
  entry = Paths.join(base, OpenSSL.Digest.sha256_hexdigest(key.bytes))
  name = NativeBuild.output_name(request.library, request.system)
  if File.lstat(entry, FILE_TIMEOUT_MS).ok?
    found = verified(request, entry, name, user)
    if found.ok? and recipe.rebuilds
      CacheFiles.used(entry)
    end

    return found if found.ok? or !recipe.rebuilds
  end

  # A little longer than the build that holds the lock may take, for its file work.
  wait_ms = recipe.limit_ms + recipe.limit_ms / 10
  lock = try locked(request, "#{entry}.lock", user, wait_ms)
  built: Result[String] = error("")
  if File.lstat(entry, FILE_TIMEOUT_MS).ok?
    built = verified(request, entry, name, user)
    if !built.ok? and recipe.rebuilds
      _ = Path.remove(entry, FILE_TIMEOUT_MS)
    end
  end

  if !File.lstat(entry, FILE_TIMEOUT_MS).ok?
    built = compile(recipe, request, compiler, target, header, base, entry, name, user, noted, digests)
  end

  _ = File.close(lock, FILE_TIMEOUT_MS)
  built
end

# The handle of the lock file of one key, locked: one build of a key runs at a time, and the others wait for it and
# then find its entry. The lock ends when the handle closes or the process dies, so a killed build never leaves it
# held. File.try_lock does not wait, so it is tried again every LOCK_PAUSE_MS for `wait_ms`, so a run that starts
# waiting just after a build began does not give up before that build ends. The file is made private like the rest of
# the cache, or must already be (private_kind): another user that could open it could hold its lock and stall every
# first build.
def locked(request: Workspace.BuildRequest, path: String, user: Int, wait_ms: Int) -> Result[File.Handle]
  help = "remove the file #{path}"
  opened = File.open(path, "create_private", FILE_TIMEOUT_MS)
  if !opened.ok?
    # A read handle: on Windows LockFileEx refuses a handle opened only to append.
    opened = File.open(path, "read", FILE_TIMEOUT_MS)
    return error(fail(request, "cannot open the lock file #{path}: #{opened.message}", help)) if !opened.ok?

    if !CacheFiles.private_kind(path, "file", user).ok?
      _ = File.close(opened.unwrap!, FILE_TIMEOUT_MS)
      return error(fail(request, "the lock file #{path} is not private to this user", help))
    end
  end

  handle = opened.unwrap!
  deadline = Time.monotonic_ms() + wait_ms
  while true
    taken = File.try_lock(handle, FILE_TIMEOUT_MS)
    if !taken.ok?
      _ = File.close(handle, FILE_TIMEOUT_MS)
      return error(fail(request, "cannot lock #{path}: #{taken.message}", ""))
    end

    return ok(handle) if taken.unwrap!

    if Time.monotonic_ms() > deadline
      _ = File.close(handle, FILE_TIMEOUT_MS)
      return error(fail(request, "another build of this module still holds #{path}", "run again when it ends"))
    end

    Task.sleep(LOCK_PAUSE_MS)
  end

  error(fail(request, "cannot lock #{path}", ""))
end

# What names the compiler in the key: what it says of its version and of its target.
def identity(request: Workspace.BuildRequest, compiler: List[String]) -> Result[List[String]]
  version = try first_line(request, compiler, "--version")
  target = try first_line(request, compiler, "-dumpmachine")
  ok([version, target])
end

# One line of the key for each search variable that is set.
def search_lines() -> List[String]
  lines: List[String] = []
  for variable in SEARCH_VARIABLES
    value = System.env(variable)
    if value.ok?
      lines = lines.push("env #{variable}=#{value.unwrap!}")
    end
  end

  lines
end

# The first line the compiler prints for one question (`--version`, `-dumpmachine`), which names it in the key.
def first_line(request: Workspace.BuildRequest, compiler: List[String], question: String) -> Result[String]
  ran = try run(request, compiler, [question], QUERY_TIMEOUT_MS)
  if ran.status != 0
    message = "the C compiler #{compiler[0]} cannot answer #{question} (status #{ran.status})"
    return error(fail(request, message, "set CC to a C compiler such as cc, gcc or clang"))
  end

  lines = ran.stdout.split("\n")
  ok(lines[0].strip)
end

# Runs the compiler words with `arguments` in the package folder; standard input is closed at once.
def run(request: Workspace.BuildRequest, compiler: List[String], arguments: List[String], ms: Int) -> Result[Ran]
  words = compiler.drop(1).concat(arguments)
  start = Process.Options(chdir: request.root, timeout_ms: START_TIMEOUT_MS)
  spawned = Process.spawn_captured(compiler[0], words, start)
  if !spawned.ok?
    message = "cannot start the C compiler #{compiler[0]}: #{spawned.message}"
    help = "install a C compiler, or set CC to one"
    if compiler.size > 1
      help = "CC is split at spaces, with no quoting: name a compiler whose path has no space, then its arguments"
    end

    return error(fail(request, message, help))
  end

  child = spawned.unwrap!
  _ = Process.close_stdin(child, START_TIMEOUT_MS)
  output = Process.output(child, ms)
  if !output.ok?
    Process.close(child)
    return error(fail(request, "the C compiler did not finish: #{output.message}", ""))
  end

  waited = Process.wait(child, START_TIMEOUT_MS)
  Process.close(child)
  return error(fail(request, "the C compiler did not finish: #{waited.message}", "")) if !waited.ok?

  out = output.unwrap!
  return error(fail(request, "a program that the C compiler started holds its output", "")) if !out.closed

  ok(Ran(status: waited.unwrap!, stdout: out.stdout, stderr: out.stderr))
end

def header_text(request: Workspace.BuildRequest, header: String) -> Result[String]
  case FrontEnd.std_source(header)
    ok(text) -> ok(text)
    error(_) -> error(fail(request, "this agentica binary carries no #{Paths.last_part(header)}", ""))
  end
end

# The SHA-256 of each file of native/, in the order of the request: of the bytes it carries for a fetched package.
def key_digests(request: Workspace.BuildRequest) -> Result[List[String]]
  return ok(request.contents.map do |bytes: Bytes| OpenSSL.Digest.sha256_hexdigest(bytes) end) if request.pinned != ""

  file_digests(request)
end

# The SHA-256 of each file of native/ in the package folder, in the order of the request.
def file_digests(request: Workspace.BuildRequest) -> Result[List[String]]
  found: List[String] = []
  for file in request.files
    case File.sha256(Paths.join(request.root, file), FILE_TIMEOUT_MS)
      ok(digest) -> found = found.push(OpenSSL.Digest.hexencode(digest))
      error(message) -> return error(fail(request, "cannot read #{file}: #{message}", ""))
    end
  end

  ok(found)
end

# Makes the `native-build` folder private to this user (or checks it) and gives the user id (-1 on Windows).
def private_base(request: Workspace.BuildRequest, base: String) -> Result[Int]
  user = CacheFiles.own_user()
  return error(fail(request, "cannot use the build cache: #{user.message}", "")) if !user.ok?

  _ = Dir.mkdir(request.cache_root, FILE_TIMEOUT_MS)
  made = CacheFiles.private_folder(base, user.unwrap!)
  return error(fail(request, "cannot use the build cache: #{made.message}", "remove the folder #{base}")) if !made.ok?

  user
end

# The library of an entry that exists: a regular file (never a link) in a folder private to this user (the compiler
# makes the library with the user's umask, and no one else can reach it through the folder), and the one its receipt
# names.
def verified(request: Workspace.BuildRequest, entry: String, name: String, user: Int) -> Result[String]
  library = Paths.join(entry, name)
  help = "remove the folder #{entry} to build again"
  problem = CacheFiles.entry_problem(entry, library, user, false, "")
  return error(fail(request, "the build cache entry is #{problem_text(problem)}", help)) if problem != ""

  ok(library)
end

def problem_text(problem: String) -> String
  return "not private to this user" if problem == CacheFiles.ENTRY_NOT_PRIVATE

  "not the one its receipt names"
end

# Builds in a new private folder and renames it into place. A concurrent build of the same key that renamed first is
# kept (and verified), and this one is removed.
def compile(
  recipe: Recipe,
  request: Workspace.BuildRequest,
  compiler: List[String],
  target: String,
  header: String,
  base: String,
  entry: String,
  name: String,
  user: Int,
  noted: Bool,
  digests: List[String],
) -> Result[String]
  temporary = try make_temp(request, base)
  made = compile_in(recipe, request, compiler, target, header, temporary, name, noted, digests)
  if !made.ok?
    _ = Path.remove(temporary, FILE_TIMEOUT_MS)
    return error(made.message)
  end

  if !Path.rename(temporary, entry, FILE_TIMEOUT_MS).ok?
    _ = Path.remove(temporary, FILE_TIMEOUT_MS)
    return verified(request, entry, name, user)
  end

  library = Paths.join(entry, name)
  recipe.built.call(library)
  ok(library)
end

# The header, the compiler run and the receipt, all in `folder`.
def compile_in(
  recipe: Recipe,
  request: Workspace.BuildRequest,
  compiler: List[String],
  target: String,
  header: String,
  folder: String,
  name: String,
  noted: Bool,
  digests: List[String],
) -> Result[Void]
  include = Paths.join(folder, INCLUDE_FOLDER)
  return error(fail(request, "cannot write the build cache", "")) if !Dir.mkdir_private(include, FILE_TIMEOUT_MS).ok?

  if !CacheFiles.write_private(Paths.join(include, Paths.last_part(recipe.header)), header.bytes).ok?
    return error(fail(request, "cannot write the build cache", ""))
  end

  output = Paths.join(folder, name)
  source = try source_of(request, folder)
  ran = try run(source, compiler, recipe.arguments.call(source, include, output, target), recipe.limit_ms)
  said = in_package(ran.stderr, source.root, request.root)
  if noted and said != ""
    IO.warn(without_line_end(said))
  end

  digest = File.sha256(output, FILE_TIMEOUT_MS)
  if ran.status != 0 or !digest.ok?
    message = "the C compiler failed with status #{ran.status}"
    if ran.status == 0
      message = "the C compiler made no library"
    end

    if !noted and said != ""
      message = "#{message}:\n#{shown(said)}"
    end

    return error(fail(request, message, "fix the C sources, or set CC to another compiler"))
  end

  # A file that changed while the compiler read it is not the one the key names: store nothing. The copy of a fetched
  # package is private, and it is not part of the entry.
  if request.pinned != ""
    return error(fail(request, "cannot write the build cache", "")) if !Path.remove(source.root, FILE_TIMEOUT_MS).ok?
  elsif try file_digests(request) != digests
    return error(fail(request, "a file of native/ changed during the build", "run again to build the new files"))
  end

  written = OpenSSL.Digest.hexencode(digest.unwrap!).bytes
  receipt = CacheFiles.write_private(Paths.join(folder, CacheFiles.RECEIPT), written)
  return error(fail(request, "cannot write the build cache", "")) if !receipt.ok?

  ok()
end

# The request to compile: the one given for a package read in place; for a fetched package, the same with its root at
# a private copy in `folder` of the files it carries.
def source_of(request: Workspace.BuildRequest, folder: String) -> Result[Workspace.BuildRequest]
  return ok(request) if request.pinned == ""

  root = Paths.join(folder, COPY_FOLDER)
  for made in [root].concat(copy_folders(request.files).map do |inner: String| Paths.join(root, inner) end)
    return error(fail(request, "cannot write the build cache", "")) if !Dir.mkdir_private(made, FILE_TIMEOUT_MS).ok?
  end

  for index in 0...request.files.size
    if !CacheFiles.write_private(Paths.join(root, request.files[index]), request.contents[index]).ok?
      return error(fail(request, "cannot write the copy of #{request.files[index]} in the build cache", ""))
    end
  end

  ok(request.with(root: root))
end

# The folders that hold `files` (relative paths joined by "/"), each once, a folder before those inside it.
def copy_folders(files: List[String]) -> List[String]
  found: List[String] = []
  for file in files
    parts = file.split("/")
    for depth in 1...parts.size
      folder = parts.take(depth).join("/")
      if !found.any? do |seen: String| seen == folder end
        found = found.push(folder)
      end
    end
  end

  found
end

# What the compiler said, with the folder of the private copy of a fetched package named by the package folder it was
# copied from, so `native/x.c:3:1: error` points at a file the user can open (the copy is removed after the build).
def in_package(text: String, copy: String, root: String) -> String
  return text if copy == root

  text.replace(copy, root)
end

# The start of the compiler's standard error, where its first error is, in at most MAX_SHOWN characters.
def shown(text: String) -> String
  trimmed = text.strip
  return trimmed if trimmed.length <= MAX_SHOWN

  "#{trimmed.slice(0, MAX_SHOWN)}..."
end

# The text as IO.warn prints it: it adds the line feed that ends the compiler's last line.
def without_line_end(text: String) -> String
  return text.slice(0, text.length - 1) if text.end_with?("\n")

  text
end

# A new private folder in `base` that only this build uses.
def make_temp(request: Workspace.BuildRequest, base: String) -> Result[String]
  failure = "no free name"
  for attempt in 0...TEMP_TRIES
    name = Paths.join(base, ".tmp-#{System.pid()}-#{attempt}-#{Random.int(0, 999999999)}")
    case Dir.mkdir_private(name, FILE_TIMEOUT_MS)
      ok(_) -> return ok(name)
      error(message) -> failure = "#{message}"
    end
  end

  error(fail(request, "cannot make a folder in the build cache: #{failure}", ""))
end

def fail(request: Workspace.BuildRequest, message: String, help: String) -> String
  return Failure.fail_key(request.file, request.key, "PKG-NATIVE-BUILD", message, Diag.Help.NoHelp) if help == ""

  Failure.fail_key(request.file, request.key, "PKG-NATIVE-BUILD", message, Failure.hint(help))
end
