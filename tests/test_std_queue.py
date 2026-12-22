"""std/queue against collections.deque: random pushes and pops, each on any version made so far."""
import json
import random
from collections import deque

import pytest

from tests.agentica_test import cli, output_lines, run, vm_environment

PROGRAM = """\
import Queue from "std/queue"

def main() -> Void
  steps = JSON.decode(IO.read(), List[List[Int]]).unwrap!
  versions: List[Queue.Queue[Int]] = [Queue.new()]
  for step in steps
    q = versions[step[0]]
    if step[1] >= 0
      q = Queue.push(q, step[1])
    else
      case Queue.pop(q)
        ok(popped) ->
          puts(popped.value)
          q = popped.remaining
        error(_) -> puts("empty")
      end
    end
    puts(JSON.encode(Queue.to_a(q)))
    puts(Queue.size(q))
    puts(Queue.empty?(q))
    puts(Queue.peek(q).unwrap_or(-1))
    versions = versions.push(q)
  end
end
"""


def steps_and_expected(seed):
    """Steps [version, value to push or -1 to pop], most on the newest version, and what deque gives for them."""
    rng = random.Random(seed)
    steps, versions, out = [], [deque()], []
    for _ in range(600):
        at = len(versions) - 1 if rng.random() < 0.8 else rng.randrange(len(versions))
        held = deque(versions[at])
        if rng.random() < 0.45:
            steps.append([at, -1])
            out.append(str(held.popleft()) if held else "empty")
        else:
            steps.append([at, rng.randrange(50)])
            held.append(steps[-1][1])
        out += [json.dumps(list(held), separators=(",", ":")), str(len(held)), str(not held).lower(),
                str(held[0] if held else -1)]
        versions.append(held)
    return steps, out


@pytest.mark.parametrize("seed", range(5))
def test_queue_matches_deque(tmp_path, seed):
    program = tmp_path / "queue.agc"
    program.write_text(PROGRAM, encoding="utf-8")
    steps, expected = steps_and_expected(seed)
    result = run(cli() + [str(program)], stdin=json.dumps(steps), env=vm_environment())
    assert result.code == 0, result.stderr
    assert output_lines(result.stdout) == expected
