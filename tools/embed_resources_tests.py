"""Unit and Bazel parity tests for tools/embed_resources.py."""

from __future__ import annotations

import argparse
import difflib
from pathlib import Path
import sys
import tempfile
import unittest

from python.runfiles import runfiles

from tools import embed_resources


_CLI_ARGS: argparse.Namespace | None = None


def compare_files(golden_path: Path, generated_path: Path) -> None:
    """Compare two files and raise AssertionError with diff if they don't match."""
    golden_content = golden_path.read_text(encoding="utf-8")
    generated_content = generated_path.read_text(encoding="utf-8")
    if golden_content != generated_content:
        diff = difflib.unified_diff(
            golden_content.splitlines(keepends=True),
            generated_content.splitlines(keepends=True),
            fromfile=str(golden_path),
            tofile=str(generated_path),
        )
        raise AssertionError(
            f"Generated file does not match golden file.\n"
            f"Golden file: {golden_path}\n"
            f"Generated file: {generated_path}\n"
            f"Diff:\n{''.join(diff)}"
        )


class EmbedResourcesTest(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)

    def _write_asset(self, name: str, payload: bytes) -> Path:
        path = self.root / name
        path.write_bytes(payload)
        return path

    def test_empty_payload(self) -> None:
        src = self._write_asset("empty.bin", b"")
        out_dir = self.root / "out"
        embed_resources.generate(out_dir, "Empty.h", {"kEmpty": src})

        self.assertEqual(
            (out_dir / "empty_bin.cpp").read_text(encoding="utf-8"),
            "unsigned char __donner_embedded_kEmpty[] = {\n"
            "};\n"
            "unsigned int __donner_embedded_kEmpty_len = 0;\n",
        )

    def test_single_byte_payload(self) -> None:
        src = self._write_asset("one.bin", bytes([0xAB]))
        out_dir = self.root / "out"
        embed_resources.generate(out_dir, "One.h", {"kOne": src})

        self.assertEqual(
            (out_dir / "one_bin.cpp").read_text(encoding="utf-8"),
            "unsigned char __donner_embedded_kOne[] = {\n"
            "  0xab\n"
            "};\n"
            "unsigned int __donner_embedded_kOne_len = 1;\n",
        )

    def test_twelve_byte_multiple_has_trailing_newline(self) -> None:
        src = self._write_asset("twelve.bin", bytes(range(12)))
        out_dir = self.root / "out"
        embed_resources.generate(out_dir, "Twelve.h", {"kTwelve": src})

        self.assertEqual(
            (out_dir / "twelve_bin.cpp").read_text(encoding="utf-8"),
            "unsigned char __donner_embedded_kTwelve[] = {\n"
            "  0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b\n"
            "};\n"
            "unsigned int __donner_embedded_kTwelve_len = 12;\n",
        )

    def test_thirteen_byte_payload_wraps_lines(self) -> None:
        src = self._write_asset("thirteen.bin", bytes(range(13)))
        out_dir = self.root / "out"
        embed_resources.generate(out_dir, "Thirteen.h", {"kThirteen": src})

        self.assertEqual(
            (out_dir / "thirteen_bin.cpp").read_text(encoding="utf-8"),
            "unsigned char __donner_embedded_kThirteen[] = {\n"
            "  0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,\n"
            "  0x0c\n"
            "};\n"
            "unsigned int __donner_embedded_kThirteen_len = 13;\n",
        )

    def test_header_generation_multiple_resources(self) -> None:
        first = self._write_asset("a.txt", b"A")
        second = self._write_asset("b.txt", b"BC")
        out_dir = self.root / "out"
        embed_resources.generate(out_dir, "Assets.h", {"kFirst": first, "kSecond": second})

        self.assertEqual(
            (out_dir / "Assets.h").read_text(encoding="utf-8"),
            "#pragma once\n\n"
            "#include <span>\n\n"
            "extern unsigned char __donner_embedded_kFirst[];\n"
            "extern unsigned int __donner_embedded_kFirst_len;\n\n"
            "namespace donner::embedded {\n"
            "inline const std::span<const unsigned char> kFirst("
            "__donner_embedded_kFirst, __donner_embedded_kFirst_len);\n"
            "}  // namespace donner::embedded\n\n"
            "extern unsigned char __donner_embedded_kSecond[];\n"
            "extern unsigned int __donner_embedded_kSecond_len;\n\n"
            "namespace donner::embedded {\n"
            "inline const std::span<const unsigned char> kSecond("
            "__donner_embedded_kSecond, __donner_embedded_kSecond_len);\n"
            "}  // namespace donner::embedded\n\n",
        )

    def test_explicit_output_cli_mode(self) -> None:
        first = self._write_asset("first.dat", b"\x01\x02")
        second = self._write_asset("second.dat", b"\xff")
        header_out = self.root / "nested" / "Explicit.h"
        cpp_first = self.root / "nested" / "custom_first.cpp"
        cpp_second = self.root / "nested" / "custom_second.cpp"

        exit_code = embed_resources.main([
            "--header",
            str(header_out),
            "--cpp-out",
            str(cpp_first),
            "--cpp-out",
            str(cpp_second),
            f"kFirst={first}",
            f"kSecond={second}",
        ])
        self.assertEqual(exit_code, 0)
        self.assertIn("__donner_embedded_kFirst[]", cpp_first.read_text(encoding="utf-8"))
        self.assertIn("__donner_embedded_kSecond[]", cpp_second.read_text(encoding="utf-8"))
        header_text = header_out.read_text(encoding="utf-8")
        self.assertIn("kFirst(__donner_embedded_kFirst", header_text)
        self.assertIn("kSecond(__donner_embedded_kSecond", header_text)

    def test_cli_rejects_invalid_invocations(self) -> None:
        src = self._write_asset("a.bin", b"x")
        invalid_invocations = [
            ["--out", str(self.root / "o"), "--header", "A.h", "missing_equals"],
            ["--out", str(self.root / "o"), "--header", "A.h", f"1BadName={src}"],
            ["--out", str(self.root / "o"), "--header", "A.h", f"kDup={src}", f"kDup={src}"],
            [
                "--out",
                str(self.root / "o"),
                "--header",
                "A.h",
                "--cpp-out",
                str(self.root / "a.cpp"),
                f"kA={src}",
            ],
            ["--header", str(self.root / "A.h"), f"kA={src}"],
            [
                "--header",
                str(self.root / "A.h"),
                "--cpp-out",
                str(self.root / "a.cpp"),
                f"kA={src}",
                f"kB={src}",
            ],
        ]
        for argv in invalid_invocations:
            with self.subTest(argv=argv), self.assertRaises(SystemExit) as ctx:
                embed_resources.main(argv)
            self.assertNotEqual(ctx.exception.code, 0)

    def test_bazel_macro_and_genrule_parity(self) -> None:
        self.assertIsNotNone(_CLI_ARGS, "Expected Bazel parity CLI arguments")
        assert _CLI_ARGS is not None

        r = runfiles.Create()
        generated_dir = Path(r.Rlocation(_CLI_ARGS.generated_files_subdir))
        produced_header = generated_dir / _CLI_ARGS.generated_header_name
        produced_cpp = generated_dir / _CLI_ARGS.generated_cpp_name
        golden_header = Path(_CLI_ARGS.golden_header_path)
        golden_cpp = Path(_CLI_ARGS.golden_cpp_path)

        self.assertTrue(produced_header.exists(), f"Missing generated header: {produced_header}")
        self.assertTrue(produced_cpp.exists(), f"Missing generated C++ file: {produced_cpp}")
        compare_files(golden_cpp, produced_cpp)
        compare_files(golden_header, produced_header)


def _parse_cli_args() -> tuple[argparse.Namespace, list[str]]:
    parser = argparse.ArgumentParser()
    parser.add_argument("--generated_header_name", required=True)
    parser.add_argument("--generated_cpp_name", required=True)
    parser.add_argument("--generated_files_subdir", required=True)
    parser.add_argument("--golden_header_path", required=True)
    parser.add_argument("--golden_cpp_path", required=True)
    return parser.parse_known_args()


if __name__ == "__main__":
    _CLI_ARGS, _remaining = _parse_cli_args()
    unittest.main(argv=[sys.argv[0], *_remaining])
