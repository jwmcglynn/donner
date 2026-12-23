#!/usr/bin/env python3
"""Deterministic compressed-size budgets for a shipped Wasm module and its JavaScript glue.

The editor package passes `--package-dir`; a standalone module passes `--wasm-file` and `--js-file`.
Budgets that do not apply to a module (the package total, the function-body and data-segment
complexity caps) are omitted from its arguments, and their checks are skipped.
Report mode still checks the artifact contracts and reports every size and complexity metric
without enforcing its numeric ceiling.

`--forbid-task-scheduler` adds one artifact contract: no function of a task scheduler, or of the
scheduled style pass that runs on one, is linked into the module. It reads the function names of
each `--wasm-symbol-map`, the `index:name` file that `--emit-symbol-map` writes beside the module
in the same link, so the shipped module keeps no name section.
"""

from __future__ import annotations

import argparse
import contextlib
import functools
import gzip
import io
import re
import tempfile
import unittest
from pathlib import Path


# Functions that are linked only when a module can create or run on a task scheduler. The worker
# entry and the style pass entry are taken by address, so post-link inlining cannot remove their
# names while any scheduler or scheduled style pass is reachable. Each pattern matches both the
# demangled and the mangled spelling.
_TASK_SCHEDULER_FUNCTIONS = (
    # The default scheduler, which `svg::Renderer` falls back to unless its options are serial.
    ("default scheduler", r"donner::tasks::DefaultTaskScheduler\(\)"
     r"|_ZN6donner5tasks20DefaultTaskSchedulerEv"),
    # Creating any scheduler.
    ("scheduler constructor", r"donner::tasks::TaskScheduler::TaskScheduler\("
     r"|_ZN6donner5tasks13TaskSchedulerC[12]E"),
    # The worker threads' entry points.
    ("worker entry", r"donner::tasks::TaskScheduler::WorkerEntry\("
     r"|_ZN6donner5tasks13TaskScheduler11WorkerEntryE"),
    ("worker loop", r"donner::tasks::TaskScheduler::workerMain\("
     r"|_ZN6donner5tasks13TaskScheduler10workerMainE"),
    # The scheduled style pass, and the only constructor that arms it.
    ("scheduled style pass", r"donner::svg::components::TryParallelStylePass\("
     r"|_ZN6donner3svg10components20TryParallelStylePassE"),
    ("style pass scheduler", r"donner::svg::StylePassScheduler::StylePassScheduler"
     r"\(donner::tasks::TaskScheduler\*\)"
     r"|_ZN6donner3svg18StylePassSchedulerC[12]EPNS_5tasks13TaskSchedulerE"),
)

# A readable Donner function name, so a map with no names, or names in an unexpected form, fails
# instead of passing for want of matches.
_READABLE_DONNER_FUNCTION = re.compile(r"donner::svg::[\w:~<>, ]+\(|^_ZN6donner3svg")


# Path prefixes that indicate a host or Bazel output-base filesystem path leaked into a shipped
# Wasm or JS bundle artifact (for example via unmapped `__FILE__` or linker paths).
_FORBIDDEN_WASM_HOST_PATH_MARKERS = (
    b"_bazel_",
    b"execroot/",
    b"/private/var/tmp/",
    b"/var/folders/",
    b"/Users/",
    b"/Volumes/",
    b"/home/",
)


def _find_forbidden_wasm_host_paths(data: bytes) -> list[bytes]:
    return [marker for marker in _FORBIDDEN_WASM_HOST_PATH_MARKERS if marker in data]


def _compressed_size(path: Path) -> int:
    return len(gzip.compress(path.read_bytes(), compresslevel=9, mtime=0))


def _package_raw_size(package_dir: Path) -> int:
    """Return bytes shipped on disk, independent of the Wasm runtime heap size."""
    return sum(path.stat().st_size for path in package_dir.rglob("*") if path.is_file())


def _check_payload_budget(
    test: unittest.TestCase,
    metric: str,
    actual: int,
    limit: int,
    message: str,
    prefix: str = "editor",
    enforce: bool = True,
) -> None:
    print(f"{prefix}-payload-budget metric={metric} actual={actual} limit={limit} "
          f"delta={actual - limit}")
    if enforce:
        test.assertLessEqual(actual, limit, message)


def _decode_u32_leb(data: bytes, offset: int) -> tuple[int, int]:
    value = 0
    for shift in range(0, 35, 7):
        if offset >= len(data):
            raise ValueError("truncated unsigned LEB128 value")
        byte = data[offset]
        offset += 1
        value |= (byte & 0x7F) << shift
        if byte < 0x80:
            return value, offset
    raise ValueError("unsigned LEB128 value exceeds 32 bits")


def _wasm_function_body_sizes(path: Path) -> list[int]:
    data = path.read_bytes()
    if data[:8] != b"\x00asm\x01\x00\x00\x00":
        raise ValueError(f"invalid WebAssembly header: {path}")

    offset = 8
    while offset < len(data):
        section_id = data[offset]
        section_size, payload_offset = _decode_u32_leb(data, offset + 1)
        section_end = payload_offset + section_size
        if section_end > len(data):
            raise ValueError(f"truncated WebAssembly section {section_id}: {path}")
        if section_id == 10:
            function_count, body_offset = _decode_u32_leb(data, payload_offset)
            body_sizes = []
            for _ in range(function_count):
                body_size, body_offset = _decode_u32_leb(data, body_offset)
                body_sizes.append(body_size)
                body_offset += body_size
                if body_offset > section_end:
                    raise ValueError(f"truncated WebAssembly function body: {path}")
            if body_offset != section_end:
                raise ValueError(f"unexpected trailing WebAssembly code bytes: {path}")
            return body_sizes
        offset = section_end

    raise ValueError(f"WebAssembly code section is missing: {path}")


def _wasm_symbol_map_names(path: Path) -> list[str]:
    """The function names of an Emscripten symbol map, one `index:name` line per function."""
    names = []
    for line in path.read_text(encoding="utf-8").splitlines():
        index, separator, name = line.partition(":")
        if not separator or not index.isdigit():
            raise ValueError(f"malformed symbol map line {line!r}: {path}")
        names.append(name)
    return names


def _task_scheduler_functions(names: list[str]) -> list[str]:
    """Each name that only a linked task scheduler or scheduled style pass brings in."""
    return [
        f"{description}: {name}"
        for name in names
        for description, pattern in _TASK_SCHEDULER_FUNCTIONS
        if re.search(pattern, name)
    ]


def _check_required_task_scheduler_functions(
    test: unittest.TestCase,
    names: list[str],
    map_name: str,
    prefix: str,
) -> None:
    test.assertTrue(
        any(_READABLE_DONNER_FUNCTION.search(name) for name in names),
        f"no readable Donner function name in {map_name}",
    )
    linked = _task_scheduler_functions(names)
    print(f"{prefix}-task-scheduler-functions map={map_name} "
          f"functions={len(names)} linked={len(linked)}")
    default_entries = [entry for entry in linked if entry.startswith("default scheduler:")]
    test.assertEqual(
        default_entries, [],
        "an explicit-scheduler module must not link DefaultTaskScheduler()",
    )
    test.assertTrue(
        any(entry.startswith("worker entry:") for entry in linked),
        f"expected TaskScheduler worker entry in {map_name}",
    )
    test.assertTrue(
        any(entry.startswith("scheduled style pass:") for entry in linked),
        f"expected TryParallelStylePass in {map_name}",
    )


def _wasm_section_vector_count(path: Path, expected_section_id: int) -> int:
    data = path.read_bytes()
    if data[:8] != b"\x00asm\x01\x00\x00\x00":
        raise ValueError(f"invalid WebAssembly header: {path}")

    offset = 8
    while offset < len(data):
        section_id = data[offset]
        section_size, payload_offset = _decode_u32_leb(data, offset + 1)
        section_end = payload_offset + section_size
        if section_end > len(data):
            raise ValueError(f"truncated WebAssembly section {section_id}: {path}")
        if section_id == expected_section_id:
            count, _ = _decode_u32_leb(data, payload_offset)
            return count
        offset = section_end

    return 0


class PackageSizeAccountingTest(unittest.TestCase):
    def test_payload_budget_rejects_overage_after_reporting_it(self) -> None:
        output = io.StringIO()
        with contextlib.redirect_stdout(output), self.assertRaises(AssertionError):
            _check_payload_budget(self, "fixture", 101, 100, "fixture exceeded")
        self.assertIn("metric=fixture actual=101 limit=100 delta=1", output.getvalue())

    def test_payload_budget_accepts_the_ceiling(self) -> None:
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            _check_payload_budget(self, "fixture", 100, 100, "fixture exceeded")
        self.assertIn("metric=fixture actual=100 limit=100 delta=0", output.getvalue())

    def test_payload_budget_reports_the_module_prefix(self) -> None:
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            _check_payload_budget(self, "fixture", 100, 100, "fixture exceeded", "renderer")
        self.assertIn("renderer-payload-budget metric=fixture actual=100", output.getvalue())

    def test_runtime_memory_reservation_is_not_counted_as_download_bytes(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            package_dir = Path(directory)
            javascript = b"-sINITIAL_MEMORY=64MB"
            wasm = b"\x00asm"
            (package_dir / "editor.js").write_bytes(javascript)
            (package_dir / "editor.wasm").write_bytes(wasm)

            self.assertEqual(_package_raw_size(package_dir), len(javascript) + len(wasm))
            self.assertLess(_package_raw_size(package_dir), 64 * 1024 * 1024)

    def test_function_body_sizes_are_read_from_the_code_section(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            wasm_path = Path(directory) / "tiny.wasm"
            wasm_path.write_bytes(b"\x00asm\x01\x00\x00\x00\x0a\x04\x01\x02\x00\x0b")
            self.assertEqual(_wasm_function_body_sizes(wasm_path), [2])

    def test_section_vector_count_is_read_from_the_requested_section(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            wasm_path = Path(directory) / "tiny.wasm"
            wasm_path.write_bytes(b"\x00asm\x01\x00\x00\x00\x0b\x07\x02\x01\x01a\x01\x01b")
            self.assertEqual(_wasm_section_vector_count(wasm_path, 11), 2)
            self.assertEqual(_wasm_section_vector_count(wasm_path, 12), 0)

    def test_jspi_ceiling_applies_only_to_primary_runtime_and_falls_back_when_omitted(self) -> None:
        self.assertEqual(_runtime_wasm_limit("editor", "editor", 1000, 600), 600)
        self.assertEqual(_runtime_wasm_limit("editor-asyncify", "editor", 1000, 600), 1000)
        self.assertEqual(_runtime_wasm_limit("editor", "editor", 1000, None), 1000)
        self.assertEqual(_runtime_wasm_limit("editor-asyncify", "editor", 1000, None), 1000)

    def test_symbol_map_names_are_read_in_function_index_order(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            symbol_map = Path(directory) / "module.js.symbols"
            draw = "donner::svg::Renderer::draw(donner::svg::SVGDocument&)"
            symbol_map.write_text(f"0:main\n1:{draw}\n")
            self.assertEqual(_wasm_symbol_map_names(symbol_map), ["main", draw])
            symbol_map.write_text("main\n")
            with self.assertRaises(ValueError):
                _wasm_symbol_map_names(symbol_map)

    def test_task_scheduler_functions_match_either_spelling(self) -> None:
        linked = [
            "donner::tasks::DefaultTaskScheduler()",
            "_ZN6donner5tasks20DefaultTaskSchedulerEv",
            "donner::tasks::TaskScheduler::TaskScheduler(donner::tasks::TaskSchedulerOptions)",
            "_ZN6donner5tasks13TaskSchedulerC2ENS0_20TaskSchedulerOptionsE",
            "donner::tasks::TaskScheduler::WorkerEntry(void*)",
            "_ZN6donner5tasks13TaskScheduler11WorkerEntryEPv",
            "donner::tasks::TaskScheduler::workerMain(donner::tasks::TaskScheduler::Worker&)",
            "donner::svg::components::TryParallelStylePass(entt::basic_registry<donner::Entity>&, "
            "donner::ParseWarningSink&, donner::tasks::TaskScheduler*, "
            "donner::svg::components::StylePassSelection)",
            "_ZN6donner3svg10components20TryParallelStylePassERN4entt14basic_registryE",
            "donner::svg::StylePassScheduler::StylePassScheduler(donner::tasks::TaskScheduler*)",
            "_ZN6donner3svg18StylePassSchedulerC1EPNS_5tasks13TaskSchedulerE",
        ]
        for name in linked:
            with self.subTest(name=name):
                self.assertEqual(len(_task_scheduler_functions([name])), 1)
        # A serial renderer links these; none of them can create or run on a scheduler.
        serial = [
            "donner::svg::Renderer::Renderer(donner::svg::RendererOptions const&, "
            "donner::svg::StylePassScheduler)",
            "donner::svg::StylePassScheduler::StylePassScheduler()",
            "donner::editor::EditorWasmTaskSchedulerOptions()",
            "_ZN6donner3svg18StylePassSchedulerC1Ev",
        ]
        self.assertEqual(_task_scheduler_functions(serial), [])

    def test_readable_donner_function_accepts_both_spellings_only(self) -> None:
        self.assertTrue(_READABLE_DONNER_FUNCTION.search("donner::svg::Renderer::draw(int)"))
        self.assertTrue(_READABLE_DONNER_FUNCTION.search("_ZN6donner3svg8Renderer4drawEv"))
        self.assertFalse(_READABLE_DONNER_FUNCTION.search("donner::svg::Renderer::draw\\28int\\29"))
        self.assertFalse(_READABLE_DONNER_FUNCTION.search("$func123"))

    def test_required_task_scheduler_check_accepts_explicit_and_rejects_default(self) -> None:
        base = [
            "donner::svg::Renderer::draw(donner::svg::SVGDocument&)",
            "donner::tasks::TaskScheduler::WorkerEntry(void*)",
            "donner::svg::components::TryParallelStylePass(int)",
        ]
        _check_required_task_scheduler_functions(self, base, "explicit.symbols", "editor")
        with self.assertRaises(AssertionError):
            _check_required_task_scheduler_functions(
                self, base + ["donner::tasks::DefaultTaskScheduler()"], "default.symbols", "editor"
            )
        with self.assertRaises(AssertionError):
            _check_required_task_scheduler_functions(self, base[:2], "no-style.symbols", "editor")
        with self.assertRaises(AssertionError):
            _check_required_task_scheduler_functions(
                self, [base[0], base[2]], "no-worker.symbols", "editor"
            )


def _runtime_wasm_limit(
    runtime_prefix: str,
    primary_prefix: str,
    default_limit: int | None,
    jspi_limit: int | None,
) -> int | None:
    if runtime_prefix == primary_prefix and jspi_limit is not None:
        return jspi_limit
    return default_limit


def _for_each_runtime(check):
    @functools.wraps(check)
    def run(test):
        for name, wasm, js in test.runtimes:
            with test.subTest(runtime=name):
                check(test, wasm, js, name)
    return run


class WasmPackageSizeTest(unittest.TestCase):
    # "enforce" fails on every limit. "structure" fails only on the function-body and data-segment
    # limits, which bound browser compile time, and reports the byte sizes. "report" fails on none.
    payload_budget_mode: str = "structure"
    package_dir: Path | None
    runtimes: list[tuple[str, Path, Path]]
    max_deployment_raw_bytes: int | None
    prefix: str
    max_wasm_raw_bytes: int
    max_wasm_gzip_bytes: int
    max_wasm_function_body_bytes: int | None
    max_jspi_wasm_raw_bytes: int | None = None
    max_jspi_wasm_gzip_bytes: int | None = None
    max_jspi_wasm_function_body_bytes: int | None = None
    max_wasm_data_segments: int | None
    max_js_raw_bytes: int
    max_js_gzip_bytes: int
    max_total_raw_bytes: int | None
    expected_js_properties: list[str]
    forbidden_js_tokens: list[str]
    wasm_symbol_maps: list[Path]
    forbid_task_scheduler: bool
    require_task_scheduler: bool

    def test_total_package_fits_raw_size_budget(self) -> None:
        if self.package_dir is None or self.max_total_raw_bytes is None:
            self.skipTest("no package directory budget for this module")
        total_raw_bytes = _package_raw_size(self.package_dir)
        print(f"{self.prefix}-package-total-size raw={total_raw_bytes}")
        runtime_sizes = [wasm.stat().st_size + js.stat().st_size for _, wasm, js in self.runtimes]
        largest_selected = total_raw_bytes - sum(runtime_sizes) + max(runtime_sizes)
        if self.max_deployment_raw_bytes is not None:
            _check_payload_budget(
                self, "deployment_raw", total_raw_bytes, self.max_deployment_raw_bytes,
                "complete dual-runtime deployment exceeded its raw storage budget", self.prefix,
                enforce=self.payload_budget_mode == "enforce",
            )
        _check_payload_budget(
            self, "total_raw", largest_selected, self.max_total_raw_bytes,
            f"{self.prefix} single-runtime package raw size exceeded its production budget",
            self.prefix, enforce=self.payload_budget_mode == "enforce",
        )

    @_for_each_runtime
    def test_javascript_bridge_contract_names_survive_minification(self, wasm_path, js_path, prefix) -> None:
        javascript = js_path.read_text(encoding="utf-8")
        for property_name in self.expected_js_properties:
            self.assertIn(
                property_name,
                javascript,
                f"JavaScript minification renamed the cross-language bridge {property_name!r}",
            )

    @_for_each_runtime
    def test_javascript_omits_backend_incompatible_runtime_support(self, wasm_path, js_path, prefix) -> None:
        javascript = js_path.read_text(encoding="utf-8")
        for token in self.forbidden_js_tokens:
            self.assertFalse(
                token in javascript,
                f"backend-incompatible JavaScript runtime support remains: {token!r}",
            )

    def test_wasm_links_no_task_scheduler(self) -> None:
        """An artifact contract, enforced in report mode too."""
        if not self.forbid_task_scheduler:
            self.skipTest("this module may link a task scheduler")
        self.assertTrue(self.wasm_symbol_maps, "--forbid-task-scheduler reads --wasm-symbol-map")
        for symbol_map in self.wasm_symbol_maps:
            with self.subTest(symbol_map=symbol_map.name):
                names = _wasm_symbol_map_names(symbol_map)
                self.assertTrue(
                    any(_READABLE_DONNER_FUNCTION.search(name) for name in names),
                    f"no readable Donner function name in {symbol_map.name}",
                )
                linked = _task_scheduler_functions(names)
                print(f"{self.prefix}-task-scheduler-functions map={symbol_map.name} "
                      f"functions={len(names)} linked={len(linked)}")
                self.assertEqual(
                    linked, [],
                    "a task scheduler or the scheduled style pass is linked into a module whose "
                    "renderers are serial; construct the renderer from constant options at the "
                    "call site (see donner/svg/renderer/Renderer.h)",
                )

    def test_wasm_links_explicit_task_scheduler_without_default(self) -> None:
        """An artifact contract for modules that create their own TaskScheduler."""
        if not self.require_task_scheduler:
            self.skipTest("this module does not require a linked task scheduler")
        self.assertTrue(self.wasm_symbol_maps, "--require-task-scheduler reads --wasm-symbol-map")
        for symbol_map in self.wasm_symbol_maps:
            with self.subTest(symbol_map=symbol_map.name):
                names = _wasm_symbol_map_names(symbol_map)
                _check_required_task_scheduler_functions(self, names, symbol_map.name, self.prefix)

    @_for_each_runtime
    def test_shipped_payload_fits_compressed_budgets(self, wasm_path, js_path, prefix) -> None:
        self.assertTrue(wasm_path.is_file(), f"missing shipped Wasm module: {wasm_path}")
        self.assertTrue(js_path.is_file(), f"missing shipped JavaScript glue: {js_path}")

        wasm_gzip_bytes = _compressed_size(wasm_path)
        js_gzip_bytes = _compressed_size(js_path)
        print(
            f"{prefix}-package-size "
            f"wasm_raw={wasm_path.stat().st_size} wasm_gzip={wasm_gzip_bytes} "
            f"js_raw={js_path.stat().st_size} js_gzip={js_gzip_bytes}"
        )
        wasm_raw_limit = _runtime_wasm_limit(
            prefix, self.prefix, self.max_wasm_raw_bytes, self.max_jspi_wasm_raw_bytes
        )
        wasm_gzip_limit = _runtime_wasm_limit(
            prefix, self.prefix, self.max_wasm_gzip_bytes, self.max_jspi_wasm_gzip_bytes
        )
        assert wasm_raw_limit is not None and wasm_gzip_limit is not None
        _check_payload_budget(
            self,
            "wasm_raw",
            wasm_path.stat().st_size,
            wasm_raw_limit,
            "Wasm module raw decode/compile size exceeded its production budget",
            prefix,
            enforce=self.payload_budget_mode == "enforce",
        )
        _check_payload_budget(
            self,
            "wasm_gzip",
            wasm_gzip_bytes,
            wasm_gzip_limit,
            "Wasm module compressed transfer size exceeded its production budget",
            prefix,
            enforce=self.payload_budget_mode == "enforce",
        )
        _check_payload_budget(
            self,
            "js_raw",
            js_path.stat().st_size,
            self.max_js_raw_bytes,
            "JavaScript glue raw parse size exceeded its production budget",
            prefix,
            enforce=self.payload_budget_mode == "enforce",
        )
        _check_payload_budget(
            self,
            "js_gzip",
            js_gzip_bytes,
            self.max_js_gzip_bytes,
            "JavaScript glue compressed transfer size exceeded its production budget",
            prefix,
            enforce=self.payload_budget_mode == "enforce",
        )

    @_for_each_runtime
    def test_wasm_functions_fit_browser_tier_compiler_budget(self, wasm_path, js_path, prefix) -> None:
        function_body_limit = _runtime_wasm_limit(
            prefix,
            self.prefix,
            self.max_wasm_function_body_bytes,
            self.max_jspi_wasm_function_body_bytes,
        )
        if function_body_limit is None:
            self.skipTest("no function-body budget for this module")
        function_body_sizes = _wasm_function_body_sizes(wasm_path)
        largest_body_bytes = max(function_body_sizes, default=0)
        print(
            f"{prefix}-wasm-function-size "
            f"largest_body={largest_body_bytes} function_count={len(function_body_sizes)}"
        )
        _check_payload_budget(
            self, "wasm_function_body", largest_body_bytes, function_body_limit,
            "one Wasm function exceeds the browser tier-compiler complexity budget", prefix,
            enforce=self.payload_budget_mode != "report",
        )

    @_for_each_runtime
    def test_static_memory_initializer_fits_browser_tier_compiler_budget(self, wasm_path, js_path, prefix) -> None:
        if self.max_wasm_data_segments is None:
            self.skipTest("no data-segment budget for this module")
        data_segment_count = _wasm_section_vector_count(wasm_path, 11)
        print(f"{prefix}-wasm-data-segments count={data_segment_count}")
        _check_payload_budget(
            self, "wasm_data_segments", data_segment_count, self.max_wasm_data_segments,
            "the Wasm module has enough passive data segments to create a pathological memory "
            "initializer", prefix, enforce=self.payload_budget_mode != "report",
        )

    @_for_each_runtime
    def test_wasm_contains_no_host_or_bazel_checkout_paths(self, wasm_path, js_path, prefix) -> None:
        del prefix
        # Emscripten's virtual POSIX filesystem creates its default web_user home directory in JS
        # runtime glue; strip that constant before scanning JS so real host home paths still fail.
        emscripten_virtual_home = b"/" + b"home/web_user"
        for artifact, data in (
            (wasm_path, wasm_path.read_bytes()),
            (js_path, js_path.read_bytes().replace(emscripten_virtual_home, b"")),
        ):
            leaked = _find_forbidden_wasm_host_paths(data)
            self.assertEqual(
                leaked,
                [],
                f"{artifact.name} contains leaked host or Bazel checkout path markers: {leaked!r}",
            )


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--package-dir", type=Path)
    parser.add_argument("--wasm-file", type=Path)
    parser.add_argument("--js-file", type=Path)
    parser.add_argument("--metric-prefix", default="editor")
    # TODO(#3326): Restore "enforce" as the default.
    parser.add_argument(
        "--payload-budget-mode", choices=("enforce", "structure", "report"), default="structure")
    parser.add_argument("--max-wasm-raw-bytes", type=int, required=True)
    parser.add_argument("--max-wasm-gzip-bytes", type=int, required=True)
    parser.add_argument("--max-wasm-function-body-bytes", type=int)
    parser.add_argument("--max-jspi-wasm-raw-bytes", type=int)
    parser.add_argument("--max-jspi-wasm-gzip-bytes", type=int)
    parser.add_argument("--max-jspi-wasm-function-body-bytes", type=int)
    parser.add_argument("--max-wasm-data-segments", type=int)
    parser.add_argument("--max-js-raw-bytes", type=int, required=True)
    parser.add_argument("--max-js-gzip-bytes", type=int, required=True)
    parser.add_argument("--max-total-raw-bytes", type=int)
    parser.add_argument("--max-deployment-raw-bytes", type=int)
    parser.add_argument("--expected-js-property", action="append", default=[])
    parser.add_argument("--forbidden-js-token", action="append", default=[])
    parser.add_argument("--wasm-symbol-map", action="append", default=[], type=Path)
    parser.add_argument("--forbid-task-scheduler", action="store_true")
    parser.add_argument("--require-task-scheduler", action="store_true")
    args, unittest_args = parser.parse_known_args()
    if args.forbid_task_scheduler and args.require_task_scheduler:
        parser.error("pass at most one of --forbid-task-scheduler and --require-task-scheduler")
    if args.package_dir is None and (args.wasm_file is None or args.js_file is None):
        parser.error("pass --package-dir, or both --wasm-file and --js-file")
    WasmPackageSizeTest.payload_budget_mode = args.payload_budget_mode
    WasmPackageSizeTest.package_dir = args.package_dir
    WasmPackageSizeTest.runtimes = [
        (args.metric_prefix, args.wasm_file or args.package_dir / "editor.wasm",
         args.js_file or args.package_dir / "editor.js"),
    ]
    WasmPackageSizeTest.max_deployment_raw_bytes = args.max_deployment_raw_bytes
    if args.max_deployment_raw_bytes is not None:
        if args.package_dir is None:
            parser.error("the deployment budget requires a package directory")
    if (args.package_dir is not None
            and (args.package_dir / "index.html").is_file()
            and "data-asyncify-fallback" in (args.package_dir / "index.html").read_text()):
        WasmPackageSizeTest.runtimes.append(
            (args.metric_prefix + "-asyncify", args.package_dir / "editor-asyncify.wasm",
             args.package_dir / "editor-asyncify.js"),
        )
    WasmPackageSizeTest.prefix = args.metric_prefix
    WasmPackageSizeTest.max_wasm_raw_bytes = args.max_wasm_raw_bytes
    WasmPackageSizeTest.max_wasm_gzip_bytes = args.max_wasm_gzip_bytes
    WasmPackageSizeTest.max_wasm_function_body_bytes = args.max_wasm_function_body_bytes
    WasmPackageSizeTest.max_jspi_wasm_raw_bytes = args.max_jspi_wasm_raw_bytes
    WasmPackageSizeTest.max_jspi_wasm_gzip_bytes = args.max_jspi_wasm_gzip_bytes
    WasmPackageSizeTest.max_jspi_wasm_function_body_bytes = args.max_jspi_wasm_function_body_bytes
    WasmPackageSizeTest.max_wasm_data_segments = args.max_wasm_data_segments
    WasmPackageSizeTest.max_js_raw_bytes = args.max_js_raw_bytes
    WasmPackageSizeTest.max_js_gzip_bytes = args.max_js_gzip_bytes
    WasmPackageSizeTest.max_total_raw_bytes = args.max_total_raw_bytes
    WasmPackageSizeTest.expected_js_properties = args.expected_js_property
    WasmPackageSizeTest.forbidden_js_tokens = args.forbidden_js_token
    WasmPackageSizeTest.wasm_symbol_maps = args.wasm_symbol_map
    WasmPackageSizeTest.forbid_task_scheduler = args.forbid_task_scheduler
    WasmPackageSizeTest.require_task_scheduler = args.require_task_scheduler
    unittest.main(argv=[__file__, *unittest_args])
