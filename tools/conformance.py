#!/usr/bin/env python3
"""The conformance matrix: which test modules prove each promised area, and the evidence a system produced.

    conformance.py modules AREA            print the modules of an area, separated by spaces (mk/test.mk uses it)
    conformance.py areas                   print the area names, in the order the workflow runs them
    conformance.py host PLATFORM           fail unless this machine is the PLATFORM that the job says it is
    conformance.py report DIR [--platform P]
                                           read the JUnit files that `make conformance-*` wrote under DIR, print what
                                           ran on this system and exit 1 when an area has no evidence; it also writes
                                           DIR/summary.json, the outcome of every case on this system
    conformance.py merge DIR [--missing-ok P,..]
                                           read DIR/*/summary.json of every system and exit 1 when a system is
                                           missing or a case ran on none of them

The platform names are system and architecture, as the release packages are named: linux-x86_64, linux-arm64,
windows-x86_64, macos-x86_64 and macos-arm64. A module that is not in an area is in EXCLUDED with the reason, and
tests/test_conformance.py checks that every tests/test_*.py file is in one or the other, so a new test cannot stay out
of the matrix by accident. Python's standard library only.

What counts as evidence: every module of an area has a JUnit file with no failure and at least one passed case, and every
skipped case has a reason that starts with one of these codes (tests/agentica_test.py writes them); the report reads the
code only, and the text after it is for the reader:
- SKIP-HOST-ONLY: the system really lacks a capability (POSIX signals, FIFOs, Windows handles). The pair (module
  or golden fixture, system) must be in HOST_ONLY_ALLOWED, which a reviewer reads; a harness limit or a product gap
  is not host-only.
- SKIP-KNOWN-ISSUE #N: the promise holds on the system but its test is missing, or the product has a bug. The
  issue number must be in KNOWN_ISSUES; the report lists every such skip as an open gap.
- SKIP-TIER: a case of the other test tier.
A skip with SKIP-BUILD (a case for a special build, or one that a special build cannot run), SKIP-HARNESS (a tool
that was not found, Wine, a root user) or with no known code fails the report: the areas run the stock build natively,
and CI installs every tool. The merge step fails when a case ran on none of the systems.
"""
from __future__ import annotations

import argparse
import json
import os
import platform
import re
import sys
import xml.etree.ElementTree as ElementTree
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

PLATFORMS = ("linux-x86_64", "linux-arm64", "windows-x86_64", "macos-x86_64", "macos-arm64")

# The code at the start of a skip reason, the issue number of SKIP-KNOWN-ISSUE, and the text for the reader:
# "SKIP-HOST-ONLY: Windows has no /proc", "SKIP-KNOWN-ISSUE #N: what has no test".
SKIP_CODE = re.compile(r"(SKIP-[A-Z]+(?:-[A-Z]+)*)(?: #(\d+))?: *(\S.*)")

# The class of each known code; "build" and "harness" are known but never evidence here.
SKIP_CLASSES = {
    "SKIP-HOST-ONLY": "host-only",
    "SKIP-KNOWN-ISSUE": "known-issue",
    "SKIP-TIER": "tier",
    "SKIP-BUILD": "build",
    "SKIP-HARNESS": "harness",
}

# The open issues that a known-issue skip may name: number -> what is missing. Closing an issue removes its skips and
# its line here in the same pull request.
KNOWN_ISSUES: dict[int, str] = {}

# The modules whose every case needs something that only Windows has.
WINDOWS_ONLY_MODULES = frozenset({
    "tests/test_process_windows.py", "tests/test_windows_console_stop.py", "tests/test_windows_filesystem_safety.py",
    "tests/test_windows_handle_counts.py", "tests/test_windows_metadata_and_locks.py",
    "tests/test_windows_process_cleanup.py",
})

# The modules whose every case needs something that only macOS has.
MACOS_ONLY_MODULES = frozenset({"tests/test_macos_run_loop.py"})
# With the modules that have some cases for macOS only: codesign.
_NEEDS_MACOS = MACOS_ONLY_MODULES | {"tests/test_exe_macho.py", "tests/test_cli_build.py"}

# The modules that have some cases a system cannot run because it really lacks the capability. A case of a module that
# is not listed for its system, as host-only, fails the report. Windows lacks POSIX signals, FIFOs, /dev/stdin, modes,
# descriptor flags, colon names, symbolic links without a privilege (tests/test_unit_test_groups.py,
# tests/test_cli_build.py) and ptys
# (tests/test_process_pty.py, tests/test_cli_compile.py,
# tests/test_terminal.py, whose console case runs on Windows only; and the descriptor flags, FIFOs and ptys of the
# Native.wait_* cases in tests/test_vm_native.py, where Windows waits only on sockets, and the SIGTERM grace of a
# child at the end of the run that tests/test_vm_crypto.py uses to hold the run open); macOS lacks non-UTF-8 names, a
# way to limit the CPUs of a process, an RLIMIT_NPROC that limits threads (tests/test_vm_native.py) and a ulimit -v
# that limits the address space (tests/test_vm_multicore.py), and codesign cannot sign a file that was cut
# (tests/test_vm_carried.py, whose case of a system that refuses executable memory uses PR_SET_MDWE, which only Linux
# has); the peak memory of tests/test_vm_list_float32.py is
# read from /proc, which only Linux has; neither loads an LD_PRELOAD library in front of glibc's
# getaddrinfo (tests/test_vm_dns.py) or fdatasync (the File.sync case of tests/test_filesystem.py), and neither
# connects a UDP socket to the any address or names its loopback interface lo (one case of tests/test_vm_udp.py,
# which Windows skips too); the other systems
# lack the Windows-only modules above and the search of NAME.com and NAME.exe in PATH (tests/test_bytecode_cache.py)
# and the file signatures of Windows and the resources of a built file (tests/test_cli_build.py);
# Windows and macOS do not drop the SYN of a connect to a full
# accept queue, so that one case of tests/test_vm_http_timeouts.py skips there (its https case, a server that never
# speaks, runs everywhere); a system with no IPv6 loopback skips the ::1 case of tests/test_vm_http_connect_to.py.
# Windows has no check mode of the young chunks (AGENTICA_GC_YOUNG=check), which tests/test_vm_multicore.py needs.
# Windows writes libgc's GC_PRINT_STATS log to gc.log or the debugger, not to the
# stderr that the collection bound of tests/test_single_binary.py reads, and macOS has no measured bound for it.
# tests/test_std_code.py ends a caller with SIGTERM, finds a child with ps, starts env from sh, kills the code and
# makes a link in five cases, and leaves a program behind with sh and spawn_group in two, as one case of
# tests/test_unit_test.py does.
# Golden fixtures named -posix or -windows are allowed by name (host_only_fixture).
_NEEDS_POSIX = frozenset({
    "tests/test_bdd_feature_hooks.py", "tests/test_bdd_integration.py", "tests/test_bdd_posix.py",
    "tests/test_check_stdin.py", "tests/test_cli_fmt.py", "tests/test_single_binary.py",
    "tests/test_filesystem.py", "tests/test_process.py", "tests/test_process_pty.py", "tests/test_source_paths.py",
    "tests/test_spec_packages.py",
    "tests/test_spec_package_native.py", "tests/test_spec_package_native_build.py",
    "tests/test_spec_package_native_download.py", "tests/test_spec_package_native_fetch.py",
    "tests/test_spec_package_native_use.py", "tests/test_spec_style.py",
    "tests/test_spec_type_at.py", "tests/test_vm_child_channel_posix.py", "tests/test_vm_diff_8.py",
    "tests/test_vm_zlib.py", "tests/test_vm_file_lines.py", "tests/test_vm_file_open_block.py",
    "tests/test_vm_file_sha256.py", "tests/test_vm_file_seek.py",
    "tests/test_vm_os.py", "tests/test_vm_stdout.py", "tests/test_vm_stop.py", "tests/test_vm_lazy_io.py",
    "tests/test_vm_multicore.py", "tests/test_bytecode_cache.py", "tests/test_check_cache.py",
    "tests/test_cli_coverage.py", "tests/test_vm_native.py", "tests/test_vm_http_proxy.py", "tests/test_vm_crypto.py",
    "tests/test_vm_dns.py", "tests/test_error_kinds.py", "tests/test_vm_signals.py", "tests/test_examples.py",
    "tests/test_cli_compile.py", "tests/test_vm_http_timeouts.py", "tests/test_terminal.py",
    "tests/test_vm_list_float32.py", "tests/test_vm_udp.py", "tests/test_unit_test.py", "tests/test_unit_test_groups.py",
    "tests/test_check_groups.py", "tests/test_std_code.py", "tests/test_vm_main_thread.py", "tests/test_cli_aot.py",
    "tests/test_vm_aot.py",
    "tests/test_cli_build.py", "tests/test_kept_on_disk.py", "tests/test_vm_carried.py",
})
_NEEDS_LINUX = frozenset({
    "tests/test_vm_diff_8.py", "tests/test_single_binary.py", "tests/test_vm_file_open_block.py", "tests/test_vm_native.py",
    "tests/test_vm_multicore.py", "tests/test_vm_dns.py", "tests/test_vm_http_timeouts.py",
    "tests/test_vm_list_float32.py", "tests/test_filesystem.py", "tests/test_vm_udp.py", "tests/test_vm_aot.py",
    "tests/test_cli_aot.py", "tests/test_vm_carried.py", "tests/test_kept_on_disk.py",
})
_NEEDS_WINDOWS = WINDOWS_ONLY_MODULES | {"tests/test_bytecode_cache.py", "tests/test_check_cache.py",
                                         "tests/test_terminal.py", "tests/test_cli_build.py"}
_NEEDS_IPV6 = frozenset({"tests/test_vm_http_connect_to.py"})
HOST_ONLY_ALLOWED = {
    "linux-x86_64": _NEEDS_WINDOWS | _NEEDS_MACOS | _NEEDS_IPV6,
    "linux-arm64": _NEEDS_WINDOWS | _NEEDS_MACOS | _NEEDS_IPV6,
    "windows-x86_64": _NEEDS_POSIX | _NEEDS_MACOS | _NEEDS_IPV6,
    "macos-x86_64": _NEEDS_WINDOWS | _NEEDS_LINUX | _NEEDS_IPV6,
    "macos-arm64": _NEEDS_WINDOWS | _NEEDS_LINUX | _NEEDS_IPV6,
}

# The reason of a golden fixture that holds the answers of the other family of systems (tests/vm_diff_support.py).
FIXTURE_VARIANT = re.compile(r"^([\w.-]+-(posix|windows)\.agc) holds the answers of")

# area -> (what it proves, modules). The order is the order of the workflow steps. The areas that mk/*.mk and the
# workflow run on their own (the build, the fixed point, the C tests and the destructive filesystem group) are steps of
# the job, not modules, so they are not here.
AREAS = {
    "cli": (
        "the command line: options, diagnostics, run, compile, test, modules, the single binary",
        [
            "tests/test_cli_forms.py", "tests/test_cli_help.py", "tests/test_cli_check.py", "tests/test_check_groups.py", "tests/test_check_interface.py", "tests/test_cli_fmt.py", "tests/test_check_stdin.py",
            "tests/test_code_session.py",
            "tests/test_spec_doc.py", "tests/test_spec_doc_site.py", "tests/test_spec_help_std.py", "tests/test_spec_lint.py", "tests/test_spec_outline.py", "tests/test_spec_symbol.py",
            "tests/test_spec_type_at.py", "tests/test_spec_refs.py", "tests/test_spec_partial.py", "tests/test_examples.py", "tests/test_modules.py",
            "tests/test_source_utf8.py", "tests/test_bdd.py", "tests/test_bdd_posix.py",
            "tests/test_bdd_feature_hooks.py", "tests/test_bdd_integration.py", "tests/test_unit_test.py",
            "tests/test_unit_test_groups.py",
            "tests/test_vm_diff_8.py",
            "tests/test_single_binary.py", "tests/test_stdlib_distribution.py", "tests/test_bytecode_cache.py",
            "tests/test_prop_cache_compiler.py", "tests/test_check_cache.py", "tests/test_cli_coverage.py",
            "tests/test_kept_on_disk.py", "tests/test_kept_tests.py",
            "tests/test_cli_compile.py", "tests/test_vm_carried.py", "tests/test_cli_build.py", "tests/test_cli_aot.py",
            "tests/test_exe_macho.py",
        ],
    ),
    "spec": (
        "the rules of the language through `check`: lexer, parser, checker, modules, bytecode",
        [
            "tests/test_spec_address.py", "tests/test_spec_alias.py", "tests/test_spec_enum_derivations.py",
            "tests/test_spec_comptime.py",
            "tests/test_spec_comptime_templates.py",
            "tests/test_spec_comptime_build.py",
            "tests/test_spec_comptime_model.py",
            "tests/test_spec_bytecode.py",
            "tests/test_spec_checker_defaults.py", "tests/test_spec_named_arguments.py",
            "tests/test_spec_checker.py", "tests/test_spec_checker_rest.py", "tests/test_spec_diagnostic.py",
            "tests/test_spec_lexer.py", "tests/test_spec_main.py", "tests/test_spec_modules.py", "tests/test_spec_private.py",
            "tests/test_spec_private_fields.py", "tests/test_spec_ref.py", "tests/test_spec_sized.py",
            "tests/test_spec_float32.py", "tests/test_spec_regex_literal.py", "tests/test_spec_task_monitor.py",
            "tests/test_spec_derive_attribute.py", "tests/test_spec_native_mark.py",
            "tests/test_spec_eag.py", "tests/test_spec_implicit_return.py", "tests/test_spec_lambdas.py",
            "tests/test_spec_format.py",
            "tests/test_spec_block_inference.py", "tests/test_spec_block_chain.py", "tests/test_spec_pipe_methods.py",
            "tests/test_spec_safe_navigation.py",
            "tests/test_spec_package_add.py", "tests/test_cli_init.py", "tests/test_spec_package_fetch.py",
            "tests/test_spec_package_native_artifact.py", "tests/test_spec_package_subdir.py",
            "tests/test_spec_package_deps.py", "tests/test_spec_package_native.py",
            "tests/test_spec_package_native_build.py", "tests/test_spec_package_native_download.py",
            "tests/test_spec_package_native_prebuilt.py", "tests/test_spec_package_native_fetch.py",
            "tests/test_spec_package_native_use.py",
            "tests/test_spec_package_override.py", "tests/test_spec_package_workspace.py", "tests/test_spec_packages.py",
            "tests/test_spec_package_test_group.py", "tests/test_spec_package_namespace.py",
            "tests/test_spec_package_version.py", "tests/test_spec_package_src.py",
            "tests/test_spec_parser.py", "tests/test_spec_style.py",
            "tests/test_spec_patterns.py", "tests/test_spec_case_differential.py", "tests/test_spec_extern.py",
            "tests/test_spec_host.py",
            "tests/test_spec_generic_structs.py",
            "tests/test_spec_errors.py", "tests/test_spec_package_agentica.py",
            "tests/test_spec_generics.py", "tests/test_spec_bytes.py", "tests/test_spec_optional.py",
            "tests/test_spec_json_enum.py", "tests/test_spec_json_lists.py", "tests/test_spec_json_node.py",
            "tests/test_spec_json_strict.py",
            "tests/test_spec_equality.py", "tests/test_spec_string_repeat.py", "tests/test_spec_string_chars.py",
            "tests/test_spec_string_distance.py", "tests/test_spec_time.py", "tests/test_spec_math.py",
            "tests/test_spec_term.py",
        ],
    ),
    "golden": (
        "the builtins and the VM, program by program, against the golden outputs",
        [
            "tests/test_vm_diff_1.py", "tests/test_vm_diff_2.py", "tests/test_vm_diff_3.py",
            "tests/test_vm_diff_4.py", "tests/test_vm_diff_5.py", "tests/test_vm_diff_6.py",
            "tests/test_vm_diff_7.py", "tests/test_vm_bits.py", "tests/test_term_encode.py", "tests/test_term_decode.py",
            "tests/test_term_peer.py",
            "tests/test_vm_heap_limit.py",
            "tests/test_vm_max_depth.py",
            "tests/test_vm_jit.py", "tests/test_aot.py", "tests/test_vm_aot.py",
            "tests/test_vm_equality.py", "tests/test_error_kinds.py", "tests/test_time.py", "tests/test_vm_list_float32.py",
        ],
    ),
    "library": (
        "std/ modules, standard streams and native calls: analysis, binary, toml, prelude, logger, clock, crypto, "
        "stdout and stderr, extern functions",
        [
            "tests/test_std_actor.py", "tests/test_spec_actor_inbox.py", "tests/test_spec_bdd_scenario.py",
            "tests/test_std_analysis.py",
            "tests/test_prop_codecs.py",
            "tests/test_std_archive.py", "tests/test_std_archive_zip.py",
            "tests/test_std_binary.py", "tests/test_std_code.py", "tests/test_std_cookie.py", "tests/test_std_derive.py", "tests/test_std_heap.py", "tests/test_std_html.py", "tests/test_std_mime.py",
            "tests/test_std_option_parser.py", "tests/test_std_queue.py",
            "tests/test_std_regex.py", "tests/test_std_toml.py", "tests/test_std_uri.py",
            "tests/test_stdlib_prelude.py",
            "tests/test_vm_logger.py", "tests/test_vm_monotonic.py", "tests/test_vm_stdout.py",
            "tests/test_vm_crypto.py", "tests/test_vm_bytes.py", "tests/test_vm_text_codecs.py",
            "tests/test_vm_native.py", "tests/test_vm_native_module.py", "tests/test_vm_main_thread.py", "tests/test_macos_run_loop.py",
            "tests/test_examples_ffi.py",
            "tests/test_examples_native_module.py",
        ],
    ),
    "files": (
        "files, directories, paths, metadata and locks",
        [
            "tests/test_filesystem.py", "tests/test_source_paths.py", "tests/test_vm_os.py",
            "tests/test_vm_file_lines.py", "tests/test_vm_file_open_block.py", "tests/test_vm_file_sha256.py",
            "tests/test_spec_file_seek.py", "tests/test_vm_file_seek.py", "tests/test_vm_zlib.py",
            "tests/test_vm_zlib_crc32.py", "tests/test_vm_lazy_io.py",
            "tests/test_windows_handle_counts.py",
            "tests/test_windows_metadata_and_locks.py",
        ],
    ),
    "processes": (
        "Process, the private channel between a parent and its child, stop signals and the bootstrap binary",
        [
            "tests/test_process.py", "tests/test_process_bdd.py", "tests/test_process_lifecycle.py",
            "tests/test_process_pty.py", "tests/test_process_windows.py", "tests/test_vm_child_channel.py",
            "tests/test_vm_child_channel_posix.py", "tests/test_vm_stop.py", "tests/test_vm_test_protocol.py",
            "tests/test_vm_session.py",
            "tests/test_platform_bootstrap.py", "tests/test_windows_console_stop.py", "tests/test_vm_signals.py",
            "tests/test_windows_process_cleanup.py", "tests/test_terminal.py",
        ],
    ),
    "tasks": (
        "tasks, channels, shared tables and timers",
        ["tests/test_spec_task_pass.py", "tests/test_vm_channel.py", "tests/test_vm_task_map.py",
         "tests/test_vm_latency.py", "tests/test_vm_shared.py", "tests/test_vm_ats.py"],
    ),
    "network": (
        "TCP, UDP, TLS and HTTP, client and server, against independent peers",
        ["tests/test_vm_tcp.py", "tests/test_vm_dns.py", "tests/test_vm_udp.py", "tests/test_vm_tls.py",
         "tests/test_vm_http.py", "tests/test_vm_http_download.py", "tests/test_vm_websocket.py",
         "tests/test_vm_http_proxy.py", "tests/test_vm_http_timeouts.py", "tests/test_vm_http_connect_to.py",
         "tests/test_prop_http.py"],
    ),
    "multicore": (
        "programs on four schedulers: the goldens, races between schedulers, the I/O thread",
        ["tests/test_vm_multicore.py"],
    ),
}

# The destructive filesystem group (make test-remove-actions): it writes one JUnit file, destructive/remove-actions.xml,
# and these modules must each have passed there. The group is the same pytest run as the area files, but in the scratch
# of an ephemeral runner, so it cannot be an area of the make targets.
DESTRUCTIVE = {
    "posix": ["tests/test_vm_os_remove.py", "tests/test_bdd_cleanup.py"],
    "windows": ["tests/test_windows_filesystem_safety.py"],
}

# Modules that are not a promised feature, or that another route runs, with the reason. test_conformance.py keeps this
# list and AREAS together equal to the test modules of the repository.
EXCLUDED = {
    "tests/test_bdd_cleanup.py": "destructive: make test-remove-actions runs it in the scratch of an Actions runner",
    "tests/test_vm_os_remove.py": "destructive: make test-remove-actions runs it in the scratch of an Actions runner",
    "tests/test_windows_filesystem_safety.py":
        "destructive: make test-remove-actions runs it in the scratch of an Actions runner",
    "tests/test_benchmarks.py": "benchmarks/run.py, a developer tool of the VM build, not the product",
    "tests/test_conformance.py": "checks this manifest itself, in make test on Linux",
    "tests/test_docker_tests.py": "the Docker launcher of the Linux developer container, not the product",
    "tests/test_release_tools.py": "tools/release.py packing; release.yml runs the packages on all four systems",
    "tests/test_shard_tests.py": "tools/shard_tests.py, the split of the test modules over the CI runners",
    "tests/test_ci_tools.py": "tools/ci_systems.py and tools/probe.py, the system picker and the probe of CI",
    "tests/test_coverage_tool.py": "tools/coverage.py: needs gcc/gcov and clang with llvm-cov; Linux `make test`",
    "tests/test_layout_check.py": "tools/layout_check.py, a binutils check of the Linux x86-64 build that ci.yml runs",
    "tests/test_site_examples.py": "the code blocks of the site, checked with the site build",
    "tests/test_site_translations.py": "tools/site_translations.py, the Spanish pages against the English ones, and "
        "tools/nix_hashes.py; pages.yml runs the tools, and this module tests them",
    "tests/test_bytecode_format_doc.py": "a check of the docs against vm/ sources, the same on every system",
    "tests/test_frontend_aot.py": "what compiler/aot takes, pure Agentica, the same on every system",
    "tests/test_frontend_bytecode.py": "frozen goldens of the front end stages; the spec and golden areas run it live",
    "tests/test_frontend_catalog.py": "frozen goldens of the front end stages; the spec and golden areas run it live",
    "tests/test_frontend_check.py": "frozen goldens of the front end stages; the spec and golden areas run it live",
    "tests/test_frontend_fmt.py": "the printer of the formatter, pure Agentica, the same on every system",
    "tests/test_frontend_format.py": "the comment attachment of the formatter, pure Agentica, the same on every system",
    "tests/test_frontend_lexer.py": "frozen goldens of the front end stages; the spec and golden areas run it live",
    "tests/test_frontend_lower.py": "frozen goldens of the front end stages; the spec and golden areas run it live",
    "tests/test_frontend_modules.py": "frozen goldens of the front end stages; the spec and golden areas run it live",
    "tests/test_frontend_parser.py": "frozen goldens of the front end stages; the spec and golden areas run it live",
    "tests/test_frontend_refreeze.py": "tools/refreeze.py, a developer tool",
    "tests/test_frontend_workspace.py": "the linker over an in-memory Workspace, the same on every system",
    "tests/test_frontend_wire.py": "the chunks of the bytecode writer, pure Agentica, the same on every system",
    "tests/test_kept_build.py": "a compile with the entries of modules, pure Agentica, the same on every system",
    "tests/test_module_entry.py": "the entries of modules, pure Agentica, the same on every system",
    "tests/test_stdlib_docs.py": "a check of the sources (docs on every export), the same on every system",
    "tests/test_skill_catalog.py": "a check of the programming skill against the catalog, the same on every system",
    "tests/test_stdlib_modules.py": "a check of stdlib/MODULES and stdlib/CORE, the same on every system",
    "tests/test_style_line_width.py": "a check of the sources (line width of stdlib/), the same on every system",
    "tests/test_style_core_purity.py": "a check of the sources (the stage folders never call the machine), the same on every system",
    "tests/test_vm_style.py": "a check of the C sources (style), the same on every system",
    "tests/test_vm_compile_commands.py": "make compile-commands, a developer tool of the build, not the product",
    "tests/test_vm_gc_build.py": "the spin hint of the vendored libgc, in the Linux binary that make vendored-test checks",
    "tests/test_timeout_guard.py": "the time limit of the test harness itself",
    "tests/test_temp_roots.py": "the temporary roots of the test harness itself, not the product",
    "tests/test_vm_trace.py": "VM tracing, a developer tool of the Linux debug builds",
}


def modules(area: str) -> list[str]:
    """The test modules of an area; an unknown name is a mistake of the caller."""
    if area not in AREAS:
        raise SystemExit(f"conformance.py: unknown area {area!r}; areas: {' '.join(AREAS)}")
    return AREAS[area][1]


def all_modules() -> list[str]:
    """Every tests/test_*.py file, as mk/test.mk names it."""
    return sorted(f"tests/{path.name}" for path in (ROOT / "tests").glob("test_*.py"))


def unclassified() -> list[str]:
    """Test modules that are in no area and not excluded."""
    known = {m for _, mods in AREAS.values() for m in mods} | set(EXCLUDED)
    return [m for m in all_modules() if m not in known]


def this_platform() -> str:
    """The platform name of the machine that runs this script, in the names of release.py."""
    machine = platform.machine().lower()
    arch = "arm64" if machine in ("arm64", "aarch64") else "x86_64" if machine in ("x86_64", "amd64") else machine
    if sys.platform.startswith("linux"):
        system = "linux"
    elif sys.platform == "darwin":
        system = "macos"
    elif sys.platform in ("win32", "cygwin", "msys"):
        system = "windows"
    else:
        system = sys.platform
    return f"{system}-{arch}"


def check_host(expected: str) -> None:
    """A runner that is not what its job name says would write evidence for the wrong system."""
    if expected not in PLATFORMS:
        raise SystemExit(f"conformance.py: unknown platform {expected!r}; platforms: {' '.join(PLATFORMS)}")
    actual = this_platform()
    if actual != expected:
        raise SystemExit(f"conformance.py: this job is {expected} but the machine is {actual}")
    print(f"host: {actual}")


class Count:
    """What one module did: passed cases, skips by kind, and the problems found. `cases` keeps the outcome of each case
    ("pass", "host-only", "known-issue" or "tier") for the merge of the systems."""

    def __init__(self) -> None:
        self.passed = 0
        self.tier = 0
        self.host_only: dict[str, int] = {}
        self.gaps: dict[str, int] = {}
        self.problems: list[str] = []
        self.cases: dict[str, str] = {}
        self.passed_by_module: dict[str, int] = {}

    @property
    def skipped_host_only(self) -> int:
        return sum(self.host_only.values())


def host_only_allowed(platform_name: str, module: str, reason: str) -> bool:
    """Whether a host-only skip is on the reviewed list: a golden variant by its name, any other case by its module."""
    variant = FIXTURE_VARIANT.match(reason)
    if variant:
        # A -windows fixture is host-only on the systems that are not Windows, and a -posix one on Windows.
        return (variant.group(2) == "windows") != platform_name.startswith("windows")
    return module in HOST_ONLY_ALLOWED.get(platform_name, frozenset())


def read_module(path: Path, module: str, platform_name: str | None = None) -> Count:
    """Count the cases of one JUnit file. `platform_name` None skips the check of the reviewed host-only list."""
    count = Count()
    if not path.is_file():
        count.problems.append("no JUnit file (the module did not finish)")
        return count
    try:
        root = ElementTree.parse(path).getroot()
    except ElementTree.ParseError as error:
        count.problems.append(f"unreadable JUnit file: {error}")
        return count
    for case in root.iter("testcase"):
        classname = case.get("classname", "")
        name = f"{classname}::{case.get('name', '')}"
        if case.find("failure") is not None or case.find("error") is not None:
            count.problems.append(f"failed: {name}")
            continue
        skipped = case.find("skipped")
        if skipped is None:
            count.passed += 1
            count.cases[name] = "pass"
            found = re.match(r"tests\.(test_\w+)", classname)
            if found:
                count.passed_by_module[found.group(1)] = count.passed_by_module.get(found.group(1), 0) + 1
            continue
        reason = (skipped.get("message") or skipped.text or "").strip()
        reason = reason.split("\n")[0]
        coded = SKIP_CODE.match(reason)
        kind = SKIP_CLASSES.get(coded.group(1)) if coded else None
        if kind is None or (coded.group(2) is not None) != (kind == "known-issue"):
            count.problems.append(f"skipped without a known SKIP- code: {name}: {reason}")
            continue
        text = coded.group(3).strip()
        if kind == "host-only":
            reason = text
            if platform_name is not None and not host_only_allowed(platform_name, module, reason):
                count.problems.append(f"host-only skip that is not on the reviewed list of {platform_name}: "
                                      f"{name}: {reason}")
                continue
            count.host_only[reason] = count.host_only.get(reason, 0) + 1
            count.cases[name] = "host-only"
        elif kind == "known-issue":
            if int(coded.group(2)) not in KNOWN_ISSUES:
                count.problems.append(f"skipped for an issue that is not in KNOWN_ISSUES: {name}: {reason}")
                continue
            reason = f"#{coded.group(2)} {text}"
            count.gaps[reason] = count.gaps.get(reason, 0) + 1
            count.cases[name] = "known-issue"
        elif kind == "tier":
            count.tier += 1
            count.cases[name] = "tier"
        elif kind == "build":
            count.problems.append(f"special-build skip in a conformance run, which runs the stock build: {name}: "
                                  f"{reason}")
        else:
            count.problems.append(f"skipped for the test harness, which a conformance run must not need: {name}: "
                                  f"{reason}")
    if count.passed == 0 and not count.problems and count.skipped_host_only == 0 and count.tier == 0 \
            and not count.gaps:
        count.problems.append("no case ran")
    return count


def read_environment(directory: Path, area: str) -> dict[str, str]:
    """The `slow=... sweep=...` line that `make conformance-area/AREA` wrote before it ran the area."""
    path = directory / area / "env.txt"
    if not path.is_file():
        return {}
    return dict(word.split("=", 1) for word in path.read_text(encoding="utf-8").split() if "=" in word)


def case_module(case: ElementTree.Element) -> str | None:
    """The test module of a JUnit case, `tests/test_x.py`: from its classname, or from its name when collecting the
    module failed (pytest then leaves the classname empty)."""
    found = re.match(r"tests\.(test_\w+)", case.get("classname") or case.get("name", ""))
    return f"tests/{found.group(1)}.py" if found else None


def split(batch: Path, directory: Path, areas: list[str], environment: str) -> list[str]:
    """Write the cases of one JUnit file, from one pytest run over several areas, as DIRECTORY/AREA/MODULE.xml with
    the env.txt of each area, as `make conformance-area/AREA` writes them. A module with no case gets no file, so the
    report says it did not finish. Returns the problems: no batch file, or a case of a module outside AREAS."""
    for area in areas:
        if area not in AREAS:
            raise SystemExit(f"conformance.py: unknown area {area!r}; areas: {' '.join(AREAS)}")
    if not batch.is_file():
        return [f"no JUnit file {batch} (the run did not finish)"]
    owner = {module: area for area in areas for module in AREAS[area][1]}
    cases: dict[str, list[ElementTree.Element]] = {}
    problems = []
    for case in ElementTree.parse(batch).getroot().iter("testcase"):
        module = case_module(case)
        if module not in owner:
            problems.append(f"a case outside {' '.join(areas)}: {case.get('classname')}::{case.get('name')}")
            continue
        cases.setdefault(module, []).append(case)
    for area in areas:
        (directory / area).mkdir(parents=True, exist_ok=True)
        (directory / area / "env.txt").write_text(environment + "\n", encoding="utf-8")
    for module, found in cases.items():
        suite = ElementTree.Element("testsuite", name="pytest", tests=str(len(found)))
        suite.extend(found)
        root = ElementTree.Element("testsuites")
        root.append(suite)
        ElementTree.ElementTree(root).write(directory / owner[module] / f"{Path(module).stem}.xml", encoding="utf-8",
                                            xml_declaration=True)
    return problems


def destructive_modules(platform_name: str) -> list[str]:
    return DESTRUCTIVE["windows" if platform_name.startswith("windows") else "posix"]


def report(directory: Path, name: str) -> tuple[str, bool]:
    """The markdown report of one system and whether every area has its evidence. It also writes summary.json."""
    lines = [f"## Conformance on {name}", "", "| area | modules | passed | host-only skips | open gaps | other tier | problems |",
             "| --- | ---: | ---: | ---: | ---: | ---: | ---: |"]
    detail: list[str] = []
    reasons: dict[str, int] = {}
    gaps: dict[str, int] = {}
    summary: dict[str, str] = {}
    tiers: dict[str, dict[str, str]] = {}
    ok = True
    for area, (_, mods) in AREAS.items():
        counts = []
        for module in mods:
            count = read_module(directory / area / (Path(module).stem + ".xml"), module, name)
            # A module that is host-only on this system proves nothing here and says why; it needs no passed case.
            host_only_module = count.passed == 0 and count.skipped_host_only > 0 and not count.problems
            counts.append((module, count, host_only_module))
            summary.update({f"{module}::{case}": outcome for case, outcome in count.cases.items()})
        tiers[area] = read_environment(directory, area)
        passed = sum(c.passed for _, c, _ in counts)
        problems = [f"{module}: {p}" for module, c, _ in counts for p in c.problems]
        if passed == 0:
            problems.append(f"{area}: no case passed")
        if not tiers[area]:
            problems.append(f"{area}: no env.txt (the area was not run by make conformance-area)")
        for _, c, _ in counts:
            for reason, number in c.host_only.items():
                reasons[reason] = reasons.get(reason, 0) + number
            for reason, number in c.gaps.items():
                gaps[reason] = gaps.get(reason, 0) + number
        ran = sum(1 for _, c, host in counts if not host and not c.problems)
        lines.append(
            f"| {area} | {ran}/{len(mods)} | {passed} | {sum(c.skipped_host_only for _, c, _ in counts)} | "
            f"{sum(sum(c.gaps.values()) for _, c, _ in counts)} | {sum(c.tier for _, c, _ in counts)} | "
            f"{len(problems)} |")
        for module, c, host in counts:
            if host:
                detail.append(f"- {area}: {module} is host-only here ({'; '.join(c.host_only)})")
        detail.extend(f"- **{area}**: {p}" for p in problems)
        if problems:
            ok = False
    path = directory / "destructive" / "remove-actions.xml"
    destructive = read_module(path, "tools/run_remove_actions.py", name)
    if not path.is_file() and not os.environ.get("CI"):
        # A developer machine cannot run the destructive group (make tests KIND=files runs it in Docker).
        destructive.problems.clear()
        detail.append("- destructive: not run here (make test-remove-actions runs it on an ephemeral CI runner)")
    else:
        for module in destructive_modules(name):
            if not destructive.passed_by_module.get(Path(module).stem):
                destructive.problems.append(f"{module} has no passed case in the destructive group")
    lines.append(f"| destructive | {len(destructive_modules(name))} | {destructive.passed} | "
                 f"{destructive.skipped_host_only} | {sum(destructive.gaps.values())} | {destructive.tier} | "
                 f"{len(destructive.problems)} |")
    detail.extend(f"- **destructive**: {p}" for p in destructive.problems)
    summary.update({f"destructive::{case}": outcome for case, outcome in destructive.cases.items()})
    if destructive.problems:
        ok = False
    lines.append("")
    slow = {env.get("slow", "") for env in tiers.values() if env}
    sweep = tiers.get("golden", {}).get("sweep", "unset")
    lines.append(f"Test tier: {'fast' if slow <= {''} else 'slow included'} in every area. "
                 f"Golden sweep: {sweep or 'unset'}.")
    lines.append("")
    if reasons:
        lines.append("Host-only skips (a capability that only some systems have):")
        lines.append("")
        lines.extend(f"- {number} x {reason}" for reason, number in sorted(reasons.items()))
        lines.append("")
    if gaps:
        lines.append("Open gaps (the promise holds here but its test is missing, or the product has a bug):")
        lines.append("")
        lines.extend(f"- {number} x {reason}" for reason, number in sorted(gaps.items()))
        lines.append("")
    if detail:
        lines.extend(["Details:", "", *detail, ""])
    lines.append("Result: " + ("every area has evidence." if ok else "evidence is missing."))
    directory.mkdir(parents=True, exist_ok=True)
    (directory / "summary.json").write_text(json.dumps({"platform": name, "cases": summary}, sort_keys=True),
                                            encoding="utf-8")
    return "\n".join(lines) + "\n", ok


def merge(directory: Path, missing_ok: tuple[str, ...] = ()) -> tuple[str, bool]:
    """Compare the summaries of every system: every case must have passed on at least one of them, and a case
    that no system ran is a test that proves nothing. A system in `missing_ok` may have no summary (a pull request
    does not run macOS Intel)."""
    summaries = {}
    for path in sorted(directory.glob("**/summary.json")):
        data = json.loads(path.read_text(encoding="utf-8"))
        summaries[data["platform"]] = data["cases"]
    lines = ["## Conformance across the systems", ""]
    problems = [f"no summary of {platform_name}" for platform_name in PLATFORMS
                if platform_name not in summaries and platform_name not in missing_ok]
    cases: dict[str, dict[str, str]] = {}
    for platform_name, found in summaries.items():
        for case, outcome in found.items():
            cases.setdefault(case, {})[platform_name] = outcome
    # A slow-tier case is not selected anywhere in the fast tier (the other tier runs it), whatever else a system says.
    never = sorted(case for case, by in cases.items() if "pass" not in by.values() and "tier" not in by.values())
    problems.extend(f"ran on no system: {case} ({', '.join(f'{p}: {o}' for p, o in sorted(cases[case].items()))})"
                    for case in never)
    ran = [name for name in PLATFORMS if name in summaries or name not in missing_ok]
    on_all = sum(1 for by in cases.values() if sum(1 for o in by.values() if o == "pass") == len(ran))
    lines.append(f"{len(cases)} cases, {on_all} passed on all {len(ran)} systems.")
    lines.append("")
    lines.append("| system | passed | host-only | open gaps |")
    lines.append("| --- | ---: | ---: | ---: |")
    for platform_name in ran:
        found = summaries.get(platform_name, {})
        lines.append(f"| {platform_name} | {sum(1 for o in found.values() if o == 'pass')} | "
                     f"{sum(1 for o in found.values() if o == 'host-only')} | "
                     f"{sum(1 for o in found.values() if o == 'known-issue')} |")
    lines.append("")
    if problems:
        lines.extend(["Problems:", "", *[f"- {problem}" for problem in problems], ""])
    lines.append("Result: " + ("every case ran on a system." if not problems else "evidence is missing."))
    return "\n".join(lines) + "\n", not problems


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("modules").add_argument("area")
    commands.add_parser("areas")
    commands.add_parser("host").add_argument("platform")
    reporter = commands.add_parser("report")
    reporter.add_argument("directory")
    reporter.add_argument("--platform", default=None)
    merger = commands.add_parser("merge")
    merger.add_argument("directory")
    merger.add_argument("--missing-ok", default="", help="platforms (comma separated) that may have no summary")
    splitter = commands.add_parser("split")
    splitter.add_argument("batch")
    splitter.add_argument("directory")
    splitter.add_argument("--env", required=True)
    splitter.add_argument("areas", nargs="+")
    args = parser.parse_args(argv)
    if args.command == "modules":
        print(" ".join(modules(args.area)))
    elif args.command == "areas":
        print(" ".join(AREAS))
    elif args.command == "host":
        check_host(args.platform)
    elif args.command == "split":
        problems = split(Path(args.batch), Path(args.directory), args.areas, args.env)
        for problem in problems:
            print(f"conformance.py split: {problem}", file=sys.stderr)
        return 1 if problems else 0
    else:
        if args.command == "merge":
            text, ok = merge(Path(args.directory), tuple(filter(None, args.missing_ok.split(","))))
        else:
            text, ok = report(Path(args.directory), args.platform or this_platform())
        sys.stdout.write(text)
        summary = os.environ.get("GITHUB_STEP_SUMMARY")
        if summary:
            with open(summary, "a", encoding="utf-8") as handle:
                handle.write(text)
        return 0 if ok else 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
