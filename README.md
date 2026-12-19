# Agentica

Agentica is a statically typed language for AI agents and humans: every program
is checked before it runs, and values never change in place. Tasks run in
parallel on several cores, and it comes with HTTP, TLS and WebSockets, packages
and C native modules. A front end written in Agentica compiles each program to
bytecode, and a C VM runs it. Both are one binary, `agentica`.

```ruby
def main() -> Void
  for text in ["4", "8", "x"]
    case text.to_i
      ok(n) -> puts("#{text} doubled is #{n * 2}")
      error(_) -> puts("#{text} is not a number")
    end
  end
end
```

```text
4 doubled is 8
8 doubled is 16
x is not a number
```

Save it as `hello.agc` and run it with `agentica hello.agc`.

**[Read the documentation →](https://www.agentica-lang.com/agentica/)**

Questions and talk: [Discord](https://discord.gg/wbNcpXYEJ4). News:
[@agentica_lang](https://x.com/agentica_lang) on X.

Contributor resources: [language specification](docs/grammar.md) · [agent
reference](.agents/skills/agentica-programming/SKILL.md) · [VM design](docs/vm/)
· [issues](https://github.com/agentica-lang/agentica/issues) ·
[examples](examples/README.md)

## Install

Each release has an archive per system (Linux and macOS on x86-64 and arm64,
Windows on x86-64), with `bin/agentica` and the licenses. Unpack one and put
its `bin` folder on your `PATH`. The [install
guide](https://www.agentica-lang.com/agentica/getting-started/) lists the
archives, the minimum system versions and the requirements to build.

## Build

```sh
git submodule update --init
make
```

This writes `dist/agentica`. The build starts from the compiled front end
checked in as `bootstrap/stage0.agcb`, so it needs only a C toolchain.

## Hello world

```sh
dist/agentica examples/hello.agc
# hello
```

## Test

```sh
make test                                      # all tests, after building the binary (pytest)
make test TESTS="tests/test_spec_checker.py"   # some files
make vm-test                                   # the C tests
```

## License

Apache-2.0 WITH LLVM-exception. See [LICENSE](LICENSE), [NOTICE](NOTICE) and
[licenses/README.md](licenses/README.md).
