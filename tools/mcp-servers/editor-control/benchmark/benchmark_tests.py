"""Smoke test for the Forma-style Donner MCP benchmark suite."""

import os
import unittest

import run_benchmark


class BenchmarkSuiteTests(unittest.TestCase):
    def test_six_task_suite_and_schema_budget(self) -> None:
        server = os.path.join(
            os.environ.get("TEST_SRCDIR", "."),
            os.environ.get("TEST_WORKSPACE", "_main"),
            "tools/mcp-servers/editor-control/editor_control_mcp_server",
        )
        if not os.path.exists(server):
            server = "tools/mcp-servers/editor-control/editor_control_mcp_server"
        self.assertTrue(os.path.exists(server), f"server binary not found: {server}")

        report = run_benchmark.run_all(server, runs=2)
        self.assertEqual(report["schema"]["agent"]["tool_count"], 5)
        self.assertLess(report["schema"]["agent"]["schema_tokens"], 1200)
        self.assertEqual(report["suite"]["passed"], 6, report["suite"])
        self.assertGreater(report["footprint"]["total_bytes"], 0)


if __name__ == "__main__":
    unittest.main()
