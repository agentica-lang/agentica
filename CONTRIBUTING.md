# Contributing

Thanks for your interest in Agentica. Bug reports, examples and fixes are
welcome.

## Issues

- Search the [issues](https://github.com/agentica-lang/agentica/issues) first.
- A bug report says the Agentica version (`agentica --version`), the system,
  the smallest program that shows the problem, and what you expected.
- Report security problems privately, as [SECURITY.md](SECURITY.md) says.

## Pull requests

1. Build and test as [AGENTS.md](AGENTS.md) says under "Commands": `make`, then
   the tests of the area you change (`make test TESTS=...`). CI runs the rest.
2. One change per pull request, with a test that fails without it.
3. A change users can see adds one line under `## [Unreleased]` in
   [CHANGELOG.md](CHANGELOG.md).
4. A language or library change also updates its documentation: see the rules
   in [AGENTS.md](AGENTS.md).

Where things live: [AGENTS.md](AGENTS.md) maps the repository, and the
[language specification](docs/grammar.md) defines the language.

By contributing you agree that your work is released under the project's
[license](LICENSE), and that you follow the
[Code of Conduct](CODE_OF_CONDUCT.md).
