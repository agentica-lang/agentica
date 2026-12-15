# The Python tests: the pytest runner (test, test-slow, test-py, py-test/%), the test groups (tests, KIND, DOCKER, WINE),
# conformance, goldens, fmt-check, check-compiler, benchmarks, jscpd (dup-check) and the Ubuntu test container. The C tests are in mk/vm-test.mk.

.PHONY: test test-slow test-py tests tests-host tests-files tests-docker tests-wine test-cli conformance conformance-report \
  fmt-check check-compiler goldens bench bench-native gc-survival gc-compare vm-latency vm-task-map test-distribution vm-golden-check dup-check dup-baseline \
  docker-test-image windows-docker-remove-check windows-docker-remove-wine-check test-remove-actions test-jit-off probe

# Tests live in tests/test_<area>.py and run through pytest; unittest.TestCase modules remain supported.
# TESTS names modules, or directories that hold them (the default is tests/). Design: references/ci.md.
# Fast Python tests:           make test [TESTS="tests/test_vm_bits.py ..."]
# Test groups:                 make tests KIND=fast|files|slow|all [DOCKER=1|WINE=1]
# More or fewer workers:       make test JOBS=8
# One shard of the modules:    make test SHARD=2/3   (also make test-slow; CI runs the shards on separate runners)
TESTS ?= tests/
TESTS_EXPLICIT = $(if $(filter file,$(origin TESTS)),,1)
# TESTS without a leading ./ or a trailing /. A directory contributes its own test_*.py files, not those of
# subdirectories.
TESTS_NORM = $(patsubst %/,%,$(patsubst ./%,%,$(TESTS)))
PY_FILES = $(filter %.py,$(TESTS_NORM))
# Modules that only run when named (make vm-latency, make vm-task-map): a directory in TESTS does not pick them up
PY_ALONE = tests/test_vm_latency.py tests/test_vm_task_map.py
ISOLATED_PY_TESTS = tests/test_vm_os_remove.py tests/test_bdd_cleanup.py tests/test_windows_filesystem_safety.py
PY_ISOLATED_SELECTED = $(filter $(ISOLATED_PY_TESTS),$(PY_FILES))
PY_DIR_TESTS = $(filter-out $(PY_ALONE) $(ISOLATED_PY_TESTS),$(foreach t,$(filter-out %.py,$(TESTS_NORM)),$(wildcard $(t)/test_*.py)))
# The slow tier starts only the modules of a directory that can have a slow case: the text "slow" (a mark or the @slow
# decorator) or "hypothesis" (a property runs in both tiers). The pattern is case-sensitive, so a module that uses the SLOW
# constant must also contain "slow" or "hypothesis"; tests/test_ci_tools.py checks it. A module named in TESTS runs anyway.
SLOW_MODULE_PATTERN = slow|hypothesis
PY_DIR_TESTS_TIER = $(if $(and $(filter-out 0,$(AGENTICA_TEST_SLOW)),$(strip $(PY_DIR_TESTS))),$(shell grep -lE '$(SLOW_MODULE_PATTERN)' $(PY_DIR_TESTS)),$(PY_DIR_TESTS))
PY_TESTS_ALL = $(sort $(filter-out $(ISOLATED_PY_TESTS),$(PY_FILES)) $(PY_DIR_TESTS_TIER))
# SHARD=I/N keeps the modules of shard I of N (tools/shard_tests.py: a fixed split balanced by the SHARD_WEIGHTS column of
# tests/shard_weights.txt: fast, slow with AGENTICA_TEST_SLOW, or the one a target sets), so CI runs the modules of one make
# test, make test-slow, make vm-sanitize-test or make vm-tsan-run on N runners.
SHARD ?=
SHARD_WEIGHTS ?= $(if $(filter-out 0,$(AGENTICA_TEST_SLOW)),slow,fast)
PY_TESTS = $(if $(SHARD),$(shell $(PYTHON) tools/shard_tests.py --weights $(SHARD_WEIGHTS) $(SHARD) $(PY_TESTS_ALL)),$(PY_TESTS_ALL))
SHARD_CHECK = $(if $(SHARD),$(if $(shell $(PYTHON) tools/shard_tests.py --valid $(SHARD) 2>/dev/null && echo ok),,$(error SHARD must be I/N with 1 <= I <= N, for example 2/3)))
# A file that is not tests/test_<area>.py (a file of another kind, or a .py file elsewhere) would build a wrong module name below
PY_NOT_DIR = $(foreach t,$(filter-out %.py,$(TESTS_NORM)),$(if $(wildcard $(t)/.),,$(t)))
PY_BAD = $(PY_NOT_DIR) $(filter-out tests/test_%.py,$(PY_FILES)) $(foreach f,$(filter tests/test_%.py,$(PY_FILES)),$(if $(findstring /,$(f:tests/%=%)),$(f)))
PY_CHECK = $(SHARD_CHECK)$(if $(strip $(PY_BAD)),$(error TESTS: $(strip $(PY_BAD)) is not a tests/test_<area>.py file))$(if $(and $(strip $(PY_DIR_TESTS)),$(if $(strip $(PY_DIR_TESTS_TIER)),,1)),$(error the slow tier selected no module of $(filter-out %.py,$(TESTS_NORM)): nothing would run))
# AGENTICA_TEST_SLOW= keeps a stray flag in the environment from turning this into a slow run.
test: $(PRODUCT)
	@: $(PY_CHECK)
	@$(MAKE) --no-print-directory test-py AGENTICA_TEST_SLOW=

# The slow tier: @slow TestCase methods and pytest functions marked slow. CI runs it after make test; locally do not run it.
test-slow: $(PRODUCT)
	@: $(PY_CHECK)
	@$(MAKE) --no-print-directory test-py AGENTICA_TEST_SLOW=1

# Hang guards, innermost first: the limit of one test (tests/agentica_test.py), then this limit of one test module,
# then the timeout-minutes of the job in ci.yml. Seconds, times AGENTICA_TEST_TIMEOUT_SCALE (default 1),
# which also stretches the deadlines inside the tests. The slow tier gets the longer base.
MODULE_BASE_LIMIT = $(if $(filter-out 0,$(AGENTICA_TEST_SLOW)),1800,600)
MODULE_LIMIT = $(shell awk -v scale='$(or $(AGENTICA_TEST_TIMEOUT_SCALE),1)' -v base=$(MODULE_BASE_LIMIT) 'BEGIN { printf "%d", base * scale }')

# One pytest process per module, run by make itself: -j gives the workers, -O (GNU make 4.0 or newer) keeps each
# module's output together, -k runs the other modules after a failure. CI requires Poetry; locally system pytest is a
# fallback when Poetry is unavailable, and tests skip only if both runners are missing.
test-py:
	@: $(PY_CHECK)
	@if [ -n "$(SHARD)" ] && [ -z "$(strip $(PY_TESTS))" ] && [ -n "$(strip $(PY_TESTS_ALL))" ]; then \
	  echo "SHARD=$(SHARD) selected no module (tools/shard_tests.py failed, or the shard is empty): nothing would run" >&2; exit 1; \
	fi
	@if [ -n "$(PY_ISOLATED_SELECTED)" ]; then \
	  echo "$(PY_ISOLATED_SELECTED) is isolated: run make tests KIND=files (Docker) or make test-remove-actions in CI" >&2; exit 1; \
	fi
	@if [ -n "$(JUNIT_DIR)" ]; then mkdir -p "$(JUNIT_DIR)"; fi
	@if [ -n "$(PY_TESTS)" ]; then \
	  if command -v $(POETRY) >/dev/null 2>&1; then \
	    pytest_runner="$(POETRY) run python -m pytest"; \
	  elif [ -n "$$CI" ]; then \
	    echo "$(POETRY) is required in CI" >&2; exit 1; \
	  elif python3 -m pytest --version >/dev/null 2>&1; then \
	    pytest_runner="python3 -m pytest"; \
	  else \
	    echo "SKIP the Python tests: $(POETRY) and system pytest are unavailable"; exit 0; \
	  fi; \
	  modules=$(words $(PY_TESTS)); jobs=$(JOBS); [ "$$modules" -lt "$$jobs" ] && jobs=$$modules; \
	  AGENTICA_TEST_JOBS=$$jobs $(MAKE) --no-print-directory -k -O -j$(JOBS) PYTEST_RUNNER="$$pytest_runner" \
	    $(addprefix py-test/,$(PY_TESTS)) \
	    || { echo "The Python tests failed" >&2; exit 1; }; \
	fi

# `timeout` (coreutils) ends a hung module: exit 124, or 137 when it had to send KILL after the 10 s of grace. Without
# the command the module runs unguarded; the per-test limit and the job timeout remain.
# JUNIT_DIR (the conformance targets set it) makes each module write DIR/<module>.xml, which tools/conformance.py reads.
PYTEST_RUNNER ?= $(POETRY) run python -m pytest
JUNIT_DIR ?=
JUNIT_ARG = $(if $(JUNIT_DIR),--junitxml=$(JUNIT_DIR)/$(patsubst test_%.py,test_%,$(notdir $*)).xml)
py-test/%: FORCE
	@echo "pytest $*"
	@if command -v timeout >/dev/null 2>&1; then \
	  timeout -k 10 $(MODULE_LIMIT) $(PYTEST_RUNNER) "$*" $(JUNIT_ARG); status=$$?; \
	  if [ $$status -eq 124 ] || [ $$status -eq 137 ]; then \
	    echo "pytest $*: hung, stopped after $(MODULE_LIMIT) s (the module limit)" >&2; \
	  fi; \
	  exit $$status; \
	else $(PYTEST_RUNNER) "$*" $(JUNIT_ARG); fi

# A probe: a few chosen checks on the built binary, the steps of probe.yml (references/ci.md, "Probe"). tools/probe.py
# reads TESTS (modules or pytest node ids), K (a -k expression), TARGET (make words), PROGRAM (an .agc file), REPEAT
# and SCHEDULERS from the environment, where make puts the variables of its command line, so no value goes through a
# shell line. Example: make probe TESTS="tests/test_vm_bits.py" REPEAT=3
probe: $(PRODUCT)
	@PROBE_MAKE="$(MAKE)" PROBE_PRODUCT="$(PRODUCT)" PROBE_ISOLATED="$(ISOLATED_PY_TESTS)" POETRY="$(POETRY)" \
	  $(PYTHON) tools/probe.py

# The tests that run the product command line on dist/agentica (make test runs them too, with the rest): the options, the
# diagnostics, the programs, `agentica test`, `agentica run`.
CLI_TESTS ?= tests/test_cli_forms.py tests/test_cli_compile.py tests/test_cli_check.py tests/test_cli_fmt.py tests/test_check_stdin.py tests/test_examples.py tests/test_filesystem.py tests/test_process.py tests/test_process_bdd.py tests/test_source_paths.py \
  tests/test_source_utf8.py tests/test_bdd.py tests/test_bdd_posix.py tests/test_modules.py tests/test_vm_diff_8.py tests/test_single_binary.py
test-cli: $(PRODUCT)
	AGENTICA_TEST_EXECUTABLE="$(CURDIR)/$(PRODUCT)" $(MAKE) --no-print-directory test-py TESTS="$(CLI_TESTS)" AGENTICA_TEST_SLOW=

# The conformance matrix (platforms.yml; tools/conformance.py has the areas and the modules of each): every area runs on
# Linux, Windows, macOS Intel and macOS ARM, and the report fails when an area has no passed case, a module did not
# finish, or a skip reason has no accepted SKIP- code (tests/agentica_test.py). conformance-area/NAME runs one area into
# $(CONFORMANCE_DIR)/NAME; conformance runs all of them (a failed area does not stop the next) and then the report. The
# tasks area runs its modules one at a time, because its timing cases need the CPU (make vm-task-map).
CONFORMANCE_DIR ?= build/conformance
CONFORMANCE_PLATFORM ?=
# The golden area samples the --max-steps sweep (the full one is the sweep of CI); env.txt records the tier and the sweep
# that the area really ran with, and the report prints them.
conformance-area/%: $(PRODUCT) FORCE
	@rm -rf "$(CONFORMANCE_DIR)/$*"
	@mkdir -p "$(CONFORMANCE_DIR)/$*"
	@sweep="$(if $(filter golden,$*),sampled,$(AGENTICA_SWEEP))"; \
	  echo "slow= sweep=$$sweep" > "$(CONFORMANCE_DIR)/$*/env.txt"; \
	  AGENTICA_SWEEP="$$sweep" $(MAKE) --no-print-directory test-py AGENTICA_TEST_SLOW= JUNIT_DIR="$(CONFORMANCE_DIR)/$*" \
	  JOBS=$(if $(filter tasks,$*),1,$(JOBS)) TESTS="$(shell $(PYTHON) tools/conformance.py modules $*)"

# conformance-batch AREAS="cli spec ..." runs the modules of those areas as one pytest with JOBS xdist workers, which
# hand out single tests, so no area waits for its slowest module before the next one starts; tools/conformance.py split
# then writes the same files as conformance-area/AREA for each area. golden runs alone (its sampled sweep reaches the
# whole process), and tasks keeps conformance-area/tasks (one module at a time). One limit guards the whole run: the
# module limit times the number of modules.
conformance-batch: $(PRODUCT) FORCE
	@if [ -z "$(strip $(AREAS))" ]; then echo "make conformance-batch needs AREAS" >&2; exit 2; fi
	@case " $(strip $(AREAS)) " in \
	  *" tasks "*) echo "conformance-batch: run tasks with make conformance-area/tasks (one module at a time)" >&2; exit 2 ;; \
	  " golden ") ;; \
	  *" golden "*) echo "conformance-batch: run golden alone (its sampled sweep reaches the whole run)" >&2; exit 2 ;; \
	esac
	@modules="$$(for area in $(AREAS); do $(PYTHON) tools/conformance.py modules $$area; done)"; \
	  sweep="$(if $(filter golden,$(AREAS)),sampled,$(AGENTICA_SWEEP))"; \
	  batch="$(CONFORMANCE_DIR)/batch-$(firstword $(AREAS)).xml"; \
	  limit=$$(( $(MODULE_LIMIT) * $$(echo $$modules | wc -w) )); \
	  for area in $(AREAS); do rm -rf "$(CONFORMANCE_DIR)/$$area"; done; \
	  mkdir -p "$(CONFORMANCE_DIR)"; rm -f "$$batch"; \
	  guard=; if command -v timeout >/dev/null 2>&1; then guard="timeout -k 10 $$limit"; fi; \
	  AGENTICA_SWEEP="$$sweep" AGENTICA_TEST_SLOW= $$guard $(PYTEST_RUNNER) $$modules -n $(JOBS) --dist worksteal \
	    --junitxml="$$batch"; status=$$?; \
	  $(PYTHON) tools/conformance.py split "$$batch" "$(CONFORMANCE_DIR)" --env "slow= sweep=$$sweep" $(AREAS) || status=1; \
	  exit $$status

conformance-report:
	$(PYTHON) tools/conformance.py report "$(CONFORMANCE_DIR)" $(if $(CONFORMANCE_PLATFORM),--platform $(CONFORMANCE_PLATFORM))

conformance: $(PRODUCT)
	@status=0; for area in $$($(PYTHON) tools/conformance.py areas); do \
	  $(MAKE) --no-print-directory conformance-area/$$area || status=1; \
	done; \
	$(MAKE) --no-print-directory conformance-report || status=1; exit $$status

# The soak of the interpreter (docs/vm/05-values-execution-builtins.md §6.4, jit-soak.yml), since `--jit on` is the
# default: the conformance areas of this system, plus the destructive group on a GitHub-hosted runner (it needs the
# prebuilt C test binaries, so vm-test-binaries comes first there), with AGENTICA_JIT=off in the environment of every
# VM the tests start (run_vm, Child, `agentica test` and its VMs inherit it; vm_environment() keeps it). A test that
# passes --jit or sets AGENTICA_JIT itself keeps its own mode, since the flag wins; tests/test_vm_jit.py has a canary
# that fails if the variable stops reaching the VMs. The mode must change no result, so a failure here is a bug of one
# tier or a test that depends on the mode; the report in the job summary names the failed cases. Locally:
# `AGENTICA_JIT=off make test` runs the whole suite (the conformance areas leave out the source checks).
test-jit-off: $(PRODUCT) $(if $(filter true,$(GITHUB_ACTIONS)),vm-test-binaries)
	@status=0; export AGENTICA_JIT=off; \
	  if [ "$${GITHUB_ACTIONS:-}" = true ]; then $(MAKE) --no-print-directory test-remove-actions || status=1; fi; \
	  $(MAKE) --no-print-directory conformance || status=1; exit $$status

# Speed check (docs/vm-benchmarks.md): make bench BENCH_ARGS="--runs 3 --size 2"
bench: $(PRODUCT)
	python3 benchmarks/run.py $(BENCH_ARGS)

# The gc_survival trace over the benchmarks, the front end and an HTTP server (#1695 F0): GC_SURVIVAL_ARGS="--sites 10"
gc-survival: $(PRODUCT)
	python3 benchmarks/gc_survival.py $(GC_SURVIVAL_ARGS)

# The collector of two builds on benchmarks/gc/parallel-records.agc (#2305), for a GC pin change:
# make gc-compare OLD=<agentica of the old pin> [NEW=dist/agentica] GC_COMPARE_ARGS="--runs 7"
gc-compare:
	@test -n "$(OLD)" || { echo "usage: make gc-compare OLD=<agentica> [NEW=<agentica>] [GC_COMPARE_ARGS=...]" >&2; exit 2; }
	@test -n "$(NEW)" -o -x "$(PRODUCT)" || { echo "gc-compare: no NEW= and no $(PRODUCT): run make first" >&2; exit 2; }
	python3 benchmarks/gc_compare.py --old "$(OLD)" --new "$(or $(NEW),$(PRODUCT))" $(GC_COMPARE_ARGS)

# The cost of one native call, module, extern def and compute def (benchmarks/native/run.py): BENCH_ARGS="--runs 9"
bench-native: $(PRODUCT)
	python3 benchmarks/native/run.py $(BENCH_ARGS)

# Task wake latency next to busy tasks (docs/vm/10-io-scheduler.md 10.2.1), alone so it has the CPU to itself
vm-latency: $(PRODUCT)
	@$(MAKE) --no-print-directory test-py TESTS=tests/test_vm_latency.py

# The timing cases of Task.map alone for the same reason
vm-task-map: $(PRODUCT)
	@$(MAKE) --no-print-directory test-py TESTS=tests/test_vm_task_map.py

# The test groups (references/ci.md): make tests KIND=fast|files|slow|all, DOCKER=1, WINE=1
#   fast   the default tier, the same as make test
#   files  the filesystem-destructive cases: the local Docker sandbox, or the Actions scratch in CI
#   slow   the @slow cases, the same as make test-slow
#   all    fast, then slow, then files
# DOCKER=1 puts the group in the Ubuntu test container; WINE=1 runs the Windows checks of it under Wine.
# TESTS= narrows only a host fast/slow selection; it is rejected with files, all, Docker or Wine.
KIND ?= fast
DOCKER ?=
WINE ?=

tests:
	@case "$(KIND)" in fast|files|slow|all) ;; *) echo "make tests: KIND must be fast, files, slow or all (got '$(KIND)')" >&2; exit 2 ;; esac
	@if [ -n "$(DOCKER)" ] && [ -n "$(WINE)" ]; then \
	  echo "make tests: choose either DOCKER=1 or WINE=1, not both" >&2; exit 2; \
	fi
	@if [ -n "$(TESTS_EXPLICIT)" ] && { [ -n "$(DOCKER)" ] || [ -n "$(WINE)" ] || [ "$(KIND)" = files ] || [ "$(KIND)" = all ]; }; then \
	  echo "make tests: TESTS= is supported only with KIND=fast or slow on the host" >&2; exit 2; \
	fi
	@if [ -n "$(WINE)" ]; then $(MAKE) --no-print-directory tests-wine KIND=$(KIND); \
	elif [ -n "$(DOCKER)" ]; then $(MAKE) --no-print-directory tests-docker KIND=$(KIND); \
	else $(MAKE) --no-print-directory tests-host KIND=$(KIND); fi

# A group on the host. `files` is never one: it always goes through Docker or the Actions scratch.
tests-host:
	@case "$(KIND)" in \
	  fast) $(MAKE) --no-print-directory test ;; \
	  slow) $(MAKE) --no-print-directory test-slow ;; \
	  files) $(MAKE) --no-print-directory tests-files ;; \
	  all) $(MAKE) --no-print-directory test && $(MAKE) --no-print-directory test-slow && \
	       $(MAKE) --no-print-directory tests-files ;; \
	esac

# The destructive group: only the Actions scratch of an ephemeral runner, or the local Docker sandbox.
tests-files:
	@if [ "$${GITHUB_ACTIONS:-}" = true ]; then $(POETRY) run python tools/run_remove_actions.py all; \
	else $(MAKE) --no-print-directory tests-docker KIND=files; fi

# A group in the Ubuntu test container: the checkout is read-only there and build/ and dist/ are own volumes.
tests-docker: docker-test-image
	tools/docker-tests.sh --image "$(TEST_IMAGE)" --mode $(KIND)

# The Windows group under Wine: the cross build runs first and the tests run in the Windows image.
tests-wine:
	@case "$(KIND)" in \
	  fast) $(MAKE) --no-print-directory windows-docker-check ;; \
	  files) $(MAKE) --no-print-directory windows-docker-build && \
	         tools/docker-tests.sh --image "$(WINDOWS_IMAGE)" --mode windows-wine-tests ;; \
	  *) echo "make tests WINE=1 runs KIND=fast or KIND=files" >&2; exit 2 ;; \
	esac

# The layout of compiler/ and stdlib/: `agentica fmt --check` lists every file that the formatter would change.
fmt-check: $(PRODUCT)
	$(PRODUCT) fmt --check compiler stdlib

# Every file of compiler/ checks as a root, with the [style] of compiler/agentica.toml: CHECK-LINE-TOO-LONG and
# CHECK-BLANK-LINE-AFTER-END included. The width of stdlib/ is tests/test_style_line_width.py's, since std/ files are
# library files that no style rule covers.
check-compiler: $(PRODUCT)
	$(PRODUCT) check compiler
# ci.yml, sweep.yml and the release tests run their checks as the targets below, so the same command works locally.

# The built binary, copied away from the checkout, still imports its std/ modules
test-distribution: $(PRODUCT)
	AGENTICA_TEST_EXECUTABLE=$(CURDIR)/$(PRODUCT) $(MAKE) --no-print-directory test-py TESTS=tests/test_stdlib_distribution.py

# make goldens FIXTURES="name ..." rewrites only those fixtures (names without .agc)
# Without FIXTURES it also rewrites the CLI output golden tests/fixtures/cli/forms.json (tests/test_cli_forms.py), the
# benchmark goldens benchmarks/programs/*.expected (benchmarks/run.py --update-goldens) and the
# front-end goldens of tests/fixtures/frontend/ from the Agentica stages (tools/refreeze.py, fast tier only: run
# `poetry run python tools/refreeze.py` with no flag to rewrite the frozen manifests of the slow tier too, slow).
goldens: $(PRODUCT)
	AGENTICA_FIXTURES="$(FIXTURES)" $(POETRY) run python -m tests.vm_diff_support
	test -n "$(FIXTURES)" || $(POETRY) run python -m tests.test_cli_forms freeze
	test -n "$(FIXTURES)" || $(PYTHON) benchmarks/run.py --update-goldens
	test -n "$(FIXTURES)" || $(POETRY) run python tools/refreeze.py --fast-only

# make vm-golden-check FIXTURES="name ..." runs the golden check of CI on only those fixtures
vm-golden-check: $(PRODUCT)
	AGENTICA_FIXTURES="$(FIXTURES)" $(PYTHON) -m tests.vm_diff_support check

JSCPD ?= tools/jscpd/node_modules/.bin/jscpd

tools/jscpd/node_modules: tools/jscpd/package.json tools/jscpd/package-lock.json
	@if [ -L $@ ]; then echo "$@ is a symlink: npm ci would empty its target; remove the link (each worktree installs its own)"; exit 1; fi
	npm ci --prefix tools/jscpd --ignore-scripts --no-audit --no-fund
	touch $@

dup-check: tools/jscpd/node_modules
	$(JSCPD) --baseline .jscpd-baseline.json --fail-on-new-clones

dup-baseline: tools/jscpd/node_modules
	$(JSCPD) --baseline .jscpd-baseline.json --update-baseline --reporters silent

# The Ubuntu test container of `make tests DOCKER=1` and `make tests KIND=files`. It builds the checkout with the
# distribution libgc and OpenSSL (no vendored dependency build), so a cold volume still finishes in a couple of
# minutes. TEST_BASE selects another Ubuntu base; `docker volume ls` lists the cached build volumes.
TEST_IMAGE ?= agentica-ubuntu-test
TEST_BASE ?= ubuntu:26.04
TEST_DOCKERFILE ?= tools/ubuntu-test.Dockerfile

docker-test-image:
	@command -v docker >/dev/null 2>&1 || { echo "make tests DOCKER=1 requires Docker" >&2; exit 1; }
	docker build --build-arg TEST_BASE="$(TEST_BASE)" -t "$(TEST_IMAGE)" -f "$(TEST_DOCKERFILE)" tools

# The Linux removal/rename cases of the destructive group, in the local Docker sandbox (Actions uses its own route).
windows-docker-remove-check:
	$(MAKE) --no-print-directory tests-docker KIND=files

# The Windows removal refusal case under Wine, the optional local compatibility check of KIND=files.
windows-docker-remove-wine-check:
	$(MAKE) --no-print-directory tests-wine KIND=files

# Native destructive regressions run only on ephemeral GitHub Actions runners.
test-remove-actions:
	$(POETRY) run python tools/run_remove_actions.py all
