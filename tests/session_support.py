"""A session of std/code (Code.open, Code.enter) that a test drives one entry at a time."""
import json
import queue
import subprocess
import threading

from tests.agentica_test import cli, compile_text, scaled, vm_environment

# Each line of standard input is a JSON list with the text of one entry; its answer is one line of JSON.
DRIVER = """\
import Code from "std/code"

def main() -> Void
  access = [Code.Access.Files, Code.Access.Env]
  session = Code.open(timeout_ms: LIMIT, max_heap: 1_000_000_000, allow: access).unwrap!
  while true
    line = IO.gets()
    return if !line.ok?

    text = JSON.decode(line.unwrap!, List[String]).unwrap![0]
    puts(JSON.encode(Code.enter(session, text).unwrap!))
    IO.flush()
  end
end
"""
LIMIT = scaled(60)


class Session:
    """The folder `tmp_path` is the working folder of the session, from which its entries import files."""

    def __init__(self, tmp_path, env=None):
        program = compile_text(DRIVER.replace("LIMIT", str(int(LIMIT * 1000))), "session_driver", tmp_path)
        self.child = subprocess.Popen([*cli(), "run", "--", str(program)], stdin=subprocess.PIPE,
                                      stdout=subprocess.PIPE, encoding="utf-8", cwd=tmp_path,
                                      env=vm_environment(env))
        self.lines = queue.Queue()
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()

    def read(self):
        for line in self.child.stdout:
            self.lines.put(line)
        self.lines.put(None)

    def enter(self, text):
        self.child.stdin.write(json.dumps([text]) + "\n")
        self.child.stdin.flush()
        line = self.lines.get(timeout=LIMIT + 10)
        assert line is not None, "the session ended"
        return json.loads(line)

    def __enter__(self):
        return self

    def __exit__(self, failure, *_):
        try:
            self.child.stdin.close()
            status = self.child.wait(timeout=60)
        finally:
            self.child.kill()
            self.child.wait()
            self.reader.join(timeout=10)
            self.child.stdout.close()
        if failure is None:
            assert status == 0


def entries(tmp_path, *texts, env=None):
    """The answers of a new session to TEXTS."""
    with Session(tmp_path, env) as session:
        return [session.enter(text) for text in texts]


def code(answer):
    return answer["problem"] and answer["problem"]["code"]


def place(answer):
    found = answer["problem"]["position"]
    return found["file"], found["line"], found["column"]


def shown(answer):
    """The value and the type of an entry without a problem, or the code of its problem."""
    return code(answer) or (answer["value"], answer["type"])
