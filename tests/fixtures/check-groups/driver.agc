import CheckGroup from "../../../compiler/analysis/check_group"
import Host from "../../../compiler/io/host"
import NativeWorkspace from "../../../compiler/io/native_workspace"
import Env from "../../../compiler/modules/link_env"
import Workspace from "../../../compiler/modules/workspace"

# `driver.agc STDLIB CACHE FILE...` prints the batches of `agentica check` over the files, one JSON line for each: the
# files that pass as a group, and those that are left to the check of the file alone. CACHE is the folder of the check
# cache, "" for none.
def main() -> Void
  args = System.args()
  paths = args.drop(2)
  workspace = NativeWorkspace.workspace()
  if args[1] != ""
    workspace = workspace.with(check_cache: entries_in(args[1]))
  end

  settings = Env.settings(workspace, args[0], Host.process_env())
  batches = CheckGroup.projects(workspace, paths).flat_map do |places: List[Int]|
    CheckGroup.batches(workspace, paths, places)
  end

  for batch in batches
    names = batch.map do |at: Int| paths[at] end
    passed: Set[String] = Set.new([])
    if names.size > 1
      passed = CheckGroup.check(names, settings).passed
    end

    left = names.select do |name: String| !passed.include?(name) end
    puts(JSON.encode([names.select do |name: String| passed.include?(name) end, left]))
  end
end

private

def entries_in(folder: String) -> Workspace.CheckCache
  Workspace.CheckCache(
    on: true,
    read: ->(key) { File.read_text(entry_path(folder, key), 5_000) },
    write: ->(key, text) { File.write_text(entry_path(folder, key), text, 5_000).ok? },
  )
end

def entry_path(folder: String, key: String) -> String = "#{folder}/#{OpenSSL.Digest.sha256_hexdigest(key.bytes)}"
