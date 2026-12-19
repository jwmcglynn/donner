"""Checks that W6's compiled-out benchmark is real and report-compatible."""

import sys
import unittest

import peer_bench_report as report
import run_peer_bench as driver


class PeerBenchVariantTest(unittest.TestCase):
    bench = ""
    ordinary = ""

    def test_compiled_out_w6_cells_are_distinct_and_parseable(self):
        groups = driver.grouped(self.bench, r"^W6_")
        cases = [case for group in groups.values() for case in group]
        compiled = [case for case in cases if "/donner_compiled_out/" in case]
        self.assertGreaterEqual(len(compiled), 3, cases)
        self.assertTrue(all(report.parse(case) is not None for case in compiled), compiled)
        self.assertTrue(any(case.startswith("W6_loop/donner_compiled_out/") for case in compiled))
        self.assertTrue(any(case.startswith("W6_fib/donner_compiled_out/") for case in compiled))
        self.assertFalse(any("/donner_zero_workers/" in case for case in cases), cases)
        self.assertFalse(any("/donner_one_worker/" in case for case in cases), cases)
        self.assertTrue(any("/serial/" in case and case.startswith("W6_") for case in cases))
        self.assertEqual(sum(len(group) for group in groups.values()), len(compiled) * 2)
        for group in groups.values():
            self.assertEqual({report.peer_of(case) for case in group},
                             {"serial", "donner_compiled_out"})

    def test_recursive_cases_validate_the_requested_tree_and_its_root_thread(self):
        def once(command):
            return driver.run_process([*command, "--benchmark_min_time=1x"])

        for bench in (self.bench, self.ordinary):
            cases = driver.list_cases(bench, r"^W6_fib/.*/cutoff:12/")
            self.assertIn("W6_fib/serial/cutoff:12/real_time", cases)
            modes = {report.peer_of(case) for case in cases}
            if bench == self.bench or "donner_compiled_out" in modes:
                self.assertEqual(modes, {"serial", "donner_compiled_out"})
            else:
                self.assertEqual(modes, {"serial", "donner_zero_workers", "donner_one_worker"})
            for case in cases:
                with self.subTest(case=case):
                    row = driver.run_case(bench, case, warmup=0, runner=once)
                    # F(30) truncated at 12 has 6,765 leaves and 6,764 internal nodes.
                    self.assertEqual(row["validated_calls"], 13529)
                    self.assertEqual(row["worker_root"], int("/donner_one_worker/" in case))
            reference = driver.run_case(bench, "W6_fib/serial/cutoff:0/real_time", 0, once)
            self.assertEqual(reference["validated_calls"], 2692537)


if __name__ == "__main__":
    PeerBenchVariantTest.bench, PeerBenchVariantTest.ordinary = sys.argv[1:3]
    unittest.main(argv=sys.argv[:1])
