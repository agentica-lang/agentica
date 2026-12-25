"""The toolkit's loop of a native module on macOS: the main run loop, woken as the page of native modules says, with a
CFRunLoopSource (tests/fixtures/native/cf_loop.c). tests/test_vm_main_thread.py has the rest on every system."""
import pytest

from tests.agentica_test import TARGET_OS, host_only, scaled
from tests.test_vm_native import agentica, literal, program, shared_library

pytestmark = host_only(TARGET_OS != "darwin", "CoreFoundation's run loop is part of macOS")

CF_LOOP = """extern module "LIBRARY"
  resource Token
  main def token() -> Token
  main def run(token: Token) -> Void
  main def dialog() -> Void
  main def end_dialog() -> Void
  def stop_loop() -> Void
  main def main_here?() -> Bool
  def loops_begun() -> Int
  def dialogs_begun() -> Int
end

def main() -> Void
  held = token()
  tasks = [Task.spawn(-> { run(held) })]
  while loops_begun() == 0
    Task.sleep(1)
  end
  puts(main_here?())
  tasks = tasks.push(Task.spawn(&dialog))
  while dialogs_begun() == 0
    Task.sleep(1)
  end
  puts([main_here?().to_s, tasks.size.to_s])
%s
end
"""

OVER = "  tasks.each do |t| Task.await(t) end"


# The source serves the calls behind one that runs a loop of its own, and a stop ends that loop too, also the quit that
# comes when main returns.
@pytest.mark.parametrize("schedulers", ["1", "4"])
@pytest.mark.parametrize("end", ["  end_dialog()\n  stop_loop()\n" + OVER, "  stop_loop()\n" + OVER, ""])
def test_a_run_loop_source_serves_and_ends_a_nested_loop(tmp_path, tmp_path_factory, schedulers, end):
    library = shared_library(tmp_path_factory, "cf_loop", "-framework", "CoreFoundation")
    path = program(tmp_path, (CF_LOOP % end).replace("LIBRARY", literal(library)))
    result = agentica("--schedulers", schedulers, "--flush-timeout", "60000", path, timeout=scaled(60))
    assert (result.code, result.stdout, result.stderr) == (0, 'true\n["true", "2"]\n', "returned\nfreed\n")
