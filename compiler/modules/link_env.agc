## What the front end reads from outside the program it compiles: the environment variables that place pkg/ libraries
## and the package cache, where the std/ sources are, the Agentica version the .agcb header names, the path of the
## running binary, and the Workspace (workspace.agc) that reads files. Nothing here reads the machine: io/host.agc does
## and passes it in.

import Problems from "../diagnostics/problem"
import Workspace from "workspace"

## The environment variables the pkg/ search and the package cache read, and the system: whether the host is Windows,
## and `os`, the name System.os gives (it picks the native library of a package). An unset variable is "".
## `local_app_data` is the user data folder of Windows, where XDG_DATA_HOME, XDG_CACHE_HOME and HOME are not read.
## `windows` is `os == "windows"`; whoever builds an Env sets both to agree.
struct Env
  agentica_path: String
  xdg_data_home: String
  xdg_cache_home: String
  home: String
  local_app_data: String
  windows: Bool
  os: String
end

## Where the std/ sources come from: the files of a stdlib/ folder (an ordinary run of the front end, with `--stdlib`),
## or the copy the binary carries, read with FrontEnd.std_source (docs/vm/08-loader-and-cli.md §9).
enum StdProvider
  Folder(String)
  Embedded
end

## What a compile does with the C of the marked functions of a program (app/kernels.agc). Off: --aot=off, --coverage
## and whatever writes no program. Denied: a --deny-* flag or --sandbox. Build: `run`, `test` and `compile`. The
## function prints a warning. `compile` also says how many functions it compiled, with the name of the file when it
## compiles several (some("") without one). The table is the build's memo between programs
## (io/native_build.agc).
enum Aot
  Off
  Denied(Fn[Problems.Problem, Void])
  Build(Fn[Problems.Problem, Void], Optional[String], ATS[String, String])
end

## The inputs of one compile: where the std/ sources are, whether this binary carries compiled BDD programs, the
## environment, the workspace that reads files, the Agentica version that the header of the .agcb file names (the
## writer's input; the linker and the checker do not read it), the path of the `agentica` binary that runs the front
## end ("" when the front end is run as an ordinary program with `agentica run`; a command that starts the binary
## again, as `test` does, takes it from here). unused says that an import alias that its file never uses is
## CHECK-UNUSED-IMPORT and a name that nothing reads is CHECK-UNUSED-VARIABLE; the query functions are lenient only
## when it is false, and then for the root files only (the imported files keep the rule): an editor adds an import, or
## a name, before it writes the first use. test_file says that the root file is a test file (`agentica test` and
## `agentica check` decide by its name): when it has no `main`, its `test_*` functions are its tests (test_main.agc).
## test_build says that the root file is the step program of `agentica test` (or a `steps.agc` that `check` reads): it
## and a test file may import the test group of the project's manifest (`group = "test"`), which no other build may.
## native_denied says that a --deny-* flag is on, so the VM refuses native code: no module is built, and the bytecode
## cache keeps the programs of such runs apart. native_policy is the native policy of the command line and of the
## environment (`--native-build`, `--native-prebuilt-only` and their variables), in the text of
## NativePrebuilt.layers_text ("" for none): the builder puts it before the manifest's, and the bytecode cache key
## holds it. std_root is the canonical path of a root file that the front end itself writes, which may import
## std/internal/ ("" for none). cores is how many CPU cores this process may use (1 when nobody said), which sets how
## many files `agentica test` runs at once.
struct Settings
  std: StdProvider
  embedded_bdd: Bool
  env: Env
  workspace: Workspace.Workspace
  version: String
  self_path: String
  unused: Bool
  test_file: Bool
  test_build: Bool
  native_denied: Bool
  native_policy: String
  std_root: String
  cores: Int
  aot: Aot = Aot.Off
end

## Settings for a stdlib/ folder and an environment. The version is "": a program that writes .agcb files sets it
## with `with(version: ...)`, and the writer refuses an empty one.
def settings(workspace: Workspace.Workspace, stdlib: String, env: Env) -> Settings
  Settings(
    std: StdProvider.Folder(stdlib),
    embedded_bdd: false,
    env: env,
    workspace: workspace,
    version: "",
    self_path: "",
    unused: true,
    test_file: false,
    test_build: false,
    native_denied: false,
    native_policy: "",
    std_root: "",
    cores: 1,
  )
end

## Settings for the std/ sources of the binary (FrontEnd.std_source), with the version the headers name and whether
## it carries the compiled BDD programs.
def embedded_settings(workspace: Workspace.Workspace, env: Env, version: String, embedded_bdd: Bool) -> Settings
  Settings(
    std: StdProvider.Embedded,
    embedded_bdd: embedded_bdd,
    env: env,
    workspace: workspace,
    version: version,
    self_path: "",
    unused: true,
    test_file: false,
    test_build: false,
    native_denied: false,
    native_policy: "",
    std_root: "",
    cores: 1,
  )
end
