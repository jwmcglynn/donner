"""Unit tests for tools/py_test_sharding.py."""

from __future__ import annotations

import io
from pathlib import Path
import tempfile
import unittest
from unittest import mock

from tools import py_test_sharding


class _AlphaTest(unittest.TestCase):
    def test_1(self) -> None:
        pass

    def test_2(self) -> None:
        pass

    def test_3(self) -> None:
        pass


class _BetaTest(unittest.TestCase):
    def test_1(self) -> None:
        pass

    def test_2(self) -> None:
        pass


class PyTestShardingTests(unittest.TestCase):
    def _suite(self) -> unittest.TestSuite:
        loader = unittest.defaultTestLoader
        return unittest.TestSuite([
            loader.loadTestsFromTestCase(_AlphaTest),
            loader.loadTestsFromTestCase(_BetaTest),
        ])

    def test_shards_partition_all_cases_evenly_and_keep_class_order(self) -> None:
        full = self._suite()
        expected = sorted(case.id() for case in py_test_sharding._flatten_tests(full))
        seen: list[str] = []
        for index in range(3):
            shard = py_test_sharding.select_shard(full, index, 3)
            ids = [case.id() for case in shard]
            self.assertEqual(ids, sorted(ids))
            self.assertLessEqual(abs(len(ids) - (len(expected) / 3)), 1)
            seen.extend(ids)
        self.assertEqual(sorted(seen), expected)

    def test_select_shard_flattens_nested_suites(self) -> None:
        loader = unittest.defaultTestLoader
        nested = unittest.TestSuite([
            unittest.TestSuite([loader.loadTestsFromTestCase(_AlphaTest)]),
            unittest.TestSuite([unittest.TestSuite([loader.loadTestsFromTestCase(_BetaTest)])]),
        ])
        shard = py_test_sharding.select_shard(nested, 0, 1)
        self.assertEqual(len(list(shard)), 5)

    def test_empty_shard_is_valid(self) -> None:
        shard = py_test_sharding.select_shard(self._suite(), 9, 10)
        self.assertEqual(list(shard), [])

    def test_invalid_shard_parameters_raise(self) -> None:
        with self.assertRaises(ValueError):
            py_test_sharding.select_shard(self._suite(), 0, 0)
        with self.assertRaises(ValueError):
            py_test_sharding.select_shard(self._suite(), -1, 2)
        with self.assertRaises(ValueError):
            py_test_sharding.select_shard(self._suite(), 2, 2)

    def test_touches_shard_status_file(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            status = Path(directory) / "shard_status"
            py_test_sharding._touch_shard_status_file({"TEST_SHARD_STATUS_FILE": str(status)})
            self.assertTrue(status.is_file())

    def test_run_unittest_main_executes_filtered_shard(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            status = Path(directory) / "shard_status"
            stream = io.StringIO()
            runner = unittest.TextTestRunner(stream=stream, verbosity=0)
            with mock.patch.object(unittest, "TextTestRunner", return_value=runner):
                with self.assertRaises(SystemExit) as exited:
                    py_test_sharding.run_unittest_main(
                        module=__name__,
                        argv=["prog", "-k", "alphatest"],
                        environ={
                            "TEST_SHARD_STATUS_FILE": str(status),
                            "TEST_TOTAL_SHARDS": "2",
                            "TEST_SHARD_INDEX": "0",
                        },
                    )
            self.assertEqual(exited.exception.code, 0)
            self.assertIn("Ran 2 tests", stream.getvalue())
            self.assertTrue(status.is_file())

    def test_run_unittest_main_supports_attached_k_flag(self) -> None:
        stream = io.StringIO()
        runner = unittest.TextTestRunner(stream=stream, verbosity=0)
        with mock.patch.object(unittest, "TextTestRunner", return_value=runner):
            with self.assertRaises(SystemExit) as exited:
                py_test_sharding.run_unittest_main(
                    module=__name__,
                    argv=["prog", "-k_BetaTest"],
                    environ={"TEST_TOTAL_SHARDS": "2", "TEST_SHARD_INDEX": "1"},
                )
        self.assertEqual(exited.exception.code, 0)
        self.assertIn("Ran 1 test", stream.getvalue())

    def test_run_unittest_main_empty_shard_exits_zero_and_touches_status(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            status = Path(directory) / "shard_status"
            stream = io.StringIO()
            runner = unittest.TextTestRunner(stream=stream, verbosity=0)
            with mock.patch.object(unittest, "TextTestRunner", return_value=runner):
                with self.assertRaises(SystemExit) as exited:
                    py_test_sharding.run_unittest_main(
                        module=__name__,
                        argv=["prog", "-k", "_BetaTest"],
                        environ={
                            "TEST_SHARD_STATUS_FILE": str(status),
                            "TEST_TOTAL_SHARDS": "5",
                            "TEST_SHARD_INDEX": "4",
                        },
                    )
            self.assertEqual(exited.exception.code, 0)
            self.assertIn("Ran 0 tests", stream.getvalue())
            self.assertTrue(status.is_file())

    def test_run_unittest_main_rejects_invalid_env(self) -> None:
        for env in (
            {"TEST_TOTAL_SHARDS": "0", "TEST_SHARD_INDEX": "0"},
            {"TEST_TOTAL_SHARDS": "2"},
            {"TEST_SHARD_INDEX": "0"},
        ):
            with self.subTest(env=env):
                with self.assertRaises(ValueError):
                    py_test_sharding.run_unittest_main(module=__name__, argv=["prog"], environ=env)

    def test_run_unittest_main_single_shard_delegates_to_unittest_main(self) -> None:
        with mock.patch.object(unittest, "main") as mocked_main:
            py_test_sharding.run_unittest_main(
                module=__name__,
                argv=["prog"],
                environ={"TEST_TOTAL_SHARDS": "1", "TEST_SHARD_INDEX": "0"},
            )
        mocked_main.assert_called_once_with(module=__name__, argv=["prog"])


if __name__ == "__main__":
    unittest.main()
