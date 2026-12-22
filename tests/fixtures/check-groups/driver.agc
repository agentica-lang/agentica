import CheckGroup from "../../../compiler/analysis/check_group"
import Host from "../../../compiler/io/host"
import NativeWorkspace from "../../../compiler/io/native_workspace"
import Env from "../../../compiler/modules/link_env"

# Prints the batches of `agentica check` over the files named after the stdlib folder, one JSON line for each:
# the files
# that pass as a group, and those that are left to the check of the file alone.
def main() -> Void
  paths = System.args().drop(1)
  settings = Env.settings(NativeWorkspace.workspace(), System.args()[0], Host.process_env())
  for batch in CheckGroup.batches(settings.workspace, paths)
    names = batch.map do |at: Int| paths[at] end
    passed: Set[String] = Set.new([])
    if names.size > 1
      passed = CheckGroup.check(names, settings).passed
    end

    puts(
      JSON.encode([
        names.select do |name: String| passed.include?(name) end,
        names.select do |name: String| !passed.include?(name) end,
      ]),
    )
  end
end
