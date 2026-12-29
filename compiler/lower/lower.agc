import Host from "../io/host"
import NativeWorkspace from "../io/native_workspace"
import Env from "../modules/link_env"
import LowerText from "lower_text"

private

# `agentica compiler/lower/lower.agc [flags] ROOT...` prints the text form of lowering each root file (lower_text.agc).
# The flags are those of link.agc: `--stdlib=DIR` (the default is stdlib), `--agentica-path=V`, `--xdg-data-home=V`,
# `--xdg-cache-home=V`, `--home=V` and `--local-app-data=V`, and `--burn=N`, which starts the lowering N VM calls
# deeper (lower_text_after). After `--parts` it prints what each module gives instead (parts_text).
def main() -> Void
  stdlib = "stdlib"
  burn = 0
  parts = false
  env = Host.process_env()
  for argument in System.args()
    if argument.start_with?("--stdlib=")
      stdlib = argument.slice(9, argument.length - 9)
    elsif argument.start_with?("--agentica-path=")
      env = env.with(agentica_path: argument.slice(16, argument.length - 16))
    elsif argument.start_with?("--xdg-data-home=")
      env = env.with(xdg_data_home: argument.slice(16, argument.length - 16))
    elsif argument.start_with?("--burn=")
      burn = argument.slice(7, argument.length - 7).to_i!
    elsif argument == "--parts"
      parts = true
    elsif argument.start_with?("--xdg-cache-home=")
      env = env.with(xdg_cache_home: argument.slice(17, argument.length - 17))
    elsif argument.start_with?("--home=")
      env = env.with(home: argument.slice(7, argument.length - 7))
    elsif argument.start_with?("--local-app-data=")
      env = env.with(local_app_data: argument.slice(17, argument.length - 17))
    else
      settings = Env.settings(NativeWorkspace.workspace(), stdlib, env)
      puts("== #{argument}")
      if parts
        puts(LowerText.parts_text(argument, settings))
      else
        puts(LowerText.lower_text_after(argument, settings, burn))
      end
    end
  end
end
