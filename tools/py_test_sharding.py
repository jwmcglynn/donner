"""Bazel test-sharding support for standard-library unittest suites.

Implements Bazel's sharding protocol (TEST_SHARD_STATUS_FILE, TEST_TOTAL_SHARDS, TEST_SHARD_INDEX)
without adding third-party dependencies. Selected cases are distributed round-robin after sorting
by test ID so uneven test classes balance across shards, then kept sorted by test ID so each
class's setUpClass/tearDownClass runs once per shard.
"""

from __future__ import annotations

import fnmatch
import os
from pathlib import Path
import sys
from typing import Iterator, Mapping
import unittest


_VERBOSITY_FLAGS = {
    "-v": 2,
    "--verbose": 2,
    "-q": 0,
    "--quiet": 0,
}


def _flatten_tests(suite: unittest.TestSuite) -> list[unittest.TestCase]:
    cases: list[unittest.TestCase] = []
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            cases.extend(_flatten_tests(item))
        else:
            cases.append(item)
    return cases


def _normalize_pattern(pattern: str) -> str:
    lowered = pattern.lower()
    if any(ch in lowered for ch in "*?["):
        return lowered
    return f"*{lowered}*"


def _matches_any_pattern(test_id: str, patterns: list[str]) -> bool:
    if not patterns:
        return True
    lowered = test_id.lower()
    return any(fnmatch.fnmatchcase(lowered, _normalize_pattern(p)) for p in patterns)


def select_shard(
    suite: unittest.TestSuite,
    shard_index: int,
    total_shards: int,
) -> unittest.TestSuite:
    """Returns a deterministic shard of ``suite`` for ``0 <= shard_index < total_shards``."""
    if total_shards < 1:
        raise ValueError(f"TEST_TOTAL_SHARDS must be >= 1, got {total_shards}")
    if shard_index < 0 or shard_index >= total_shards:
        raise ValueError(
            f"TEST_SHARD_INDEX must be in [0, {total_shards}), got {shard_index}"
        )
    ordered = sorted(_flatten_tests(suite), key=lambda case: case.id())
    selected = [
        case for index, case in enumerate(ordered) if index % total_shards == shard_index
    ]
    return unittest.TestSuite(selected)


def _touch_shard_status_file(environ: Mapping[str, str]) -> None:
    status_file = environ.get("TEST_SHARD_STATUS_FILE", "")
    if status_file:
        Path(status_file).touch(exist_ok=True)


def _parse_shard_env(environ: Mapping[str, str]) -> tuple[int, int] | None:
    raw_total = environ.get("TEST_TOTAL_SHARDS", "")
    raw_index = environ.get("TEST_SHARD_INDEX", "")
    if not raw_total and not raw_index:
        return None
    if not raw_total or not raw_index:
        raise ValueError("Both TEST_TOTAL_SHARDS and TEST_SHARD_INDEX must be set together")
    total_shards = int(raw_total)
    shard_index = int(raw_index)
    if total_shards < 1 or shard_index < 0 or shard_index >= total_shards:
        raise ValueError(
            f"Invalid shard configuration: index={shard_index}, total={total_shards}"
        )
    return shard_index, total_shards


def _consume_pattern_arg(arg: str, iterator: Iterator[str]) -> str:
    if arg != "-k":
        return arg[2:]
    try:
        return next(iterator)
    except StopIteration as exc:
        raise ValueError("Expected pattern argument after -k") from exc


def _parse_shard_args(args: list[str]) -> tuple[int, list[str], list[str]]:
    verbosity = 1
    names: list[str] = []
    patterns: list[str] = []
    iterator = iter(args)
    for arg in iterator:
        if arg in _VERBOSITY_FLAGS:
            verbosity = _VERBOSITY_FLAGS[arg]
        elif arg.startswith("-k"):
            patterns.append(_consume_pattern_arg(arg, iterator))
        elif arg.startswith("-"):
            raise ValueError(f"Unsupported sharded unittest flag: {arg}")
        else:
            names.append(arg)
    return verbosity, names, patterns


def _load_filtered_suite(
    module: object,
    names: list[str],
    patterns: list[str],
) -> unittest.TestSuite:
    target_module = sys.modules[module] if isinstance(module, str) else module
    loader = unittest.defaultTestLoader
    suite = (
        loader.loadTestsFromNames(names, target_module)
        if names
        else loader.loadTestsFromModule(target_module)
    )
    if not patterns:
        return suite
    filtered = [
        case for case in _flatten_tests(suite)
        if _matches_any_pattern(case.id(), patterns)
    ]
    return unittest.TestSuite(filtered)


def run_unittest_main(
    module: object = "__main__",
    argv: list[str] | None = None,
    environ: Mapping[str, str] | None = None,
) -> None:
    """Runs unittest for ``module``, honoring Bazel's sharding environment variables."""
    env = os.environ if environ is None else environ
    _touch_shard_status_file(env)

    parsed = _parse_shard_env(env)
    if parsed is None or parsed[1] == 1:
        unittest.main(module=module, argv=argv)
        return

    shard_index, total_shards = parsed
    args = list(sys.argv[1:] if argv is None else argv[1:])
    verbosity, names, patterns = _parse_shard_args(args)
    suite = _load_filtered_suite(module, names, patterns)
    shard_suite = select_shard(suite, shard_index, total_shards)
    result = unittest.TextTestRunner(verbosity=verbosity).run(shard_suite)
    sys.exit(0 if result.wasSuccessful() else 1)
