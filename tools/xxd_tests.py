"""Unit and CLI tests for tools/xxd.py and its integration with tools/embed_resources.py."""

from __future__ import annotations

import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

try:
    from tools import test_timing
except ModuleNotFoundError:  # Standalone execution outside Bazel.
    import test_timing  # type: ignore[no-redef]

import embed_resources
import xxd


def _xxd_command() -> list[str]:
    if os.environ.get("TEST_SRCDIR") or os.environ.get("RUNFILES_MANIFEST_FILE"):
        from python.runfiles import runfiles

        locator = runfiles.Create()
        for candidate in ("_main/tools/xxd", "donner/tools/xxd"):
            resolved = locator.Rlocation(candidate)
            if resolved and Path(resolved).exists():
                return [resolved]
        raise AssertionError("Could not locate //tools:xxd binary in Bazel runfiles")
    return [sys.executable, str(Path(__file__).with_name("xxd.py"))]


class SanitizeIdentifierTest(unittest.TestCase):
    def test_alphanumeric_and_punctuation(self) -> None:
        self.assertEqual(xxd.sanitize_identifier("__donner_embedded_kFont"), "__donner_embedded_kFont")
        self.assertEqual(xxd.sanitize_identifier("dir/my-file.svg"), "dir_my_file_svg")
        self.assertEqual(xxd.sanitize_identifier("caf\u00e9.bin"), "caf__bin")

    def test_leading_digit_gets_double_underscore_prefix(self) -> None:
        self.assertEqual(xxd.sanitize_identifier("0asset.bin"), "__0asset_bin")
        self.assertEqual(xxd.sanitize_identifier("9"), "__9")

    def test_capitalize(self) -> None:
        self.assertEqual(xxd.sanitize_identifier("my-asset.bin", capitalize=True), "MY_ASSET_BIN")
        self.assertEqual(xxd.sanitize_identifier("1abc", capitalize=True), "__1ABC")

    def test_empty_name_rejected(self) -> None:
        with self.assertRaisesRegex(ValueError, "empty"):
            xxd.sanitize_identifier("")


class FormatCIncludeTest(unittest.TestCase):
    def test_empty_payload(self) -> None:
        self.assertEqual(
            xxd.format_c_include(b"", "empty_asset"),
            "unsigned char empty_asset[] = {\n};\nunsigned int empty_asset_len = 0;\n",
        )

    def test_single_byte(self) -> None:
        self.assertEqual(
            xxd.format_c_include(b"\x0a", "one"),
            "unsigned char one[] = {\n  0x0a\n};\nunsigned int one_len = 1;\n",
        )

    def test_partial_line_eleven_bytes(self) -> None:
        data = bytes(range(11))
        self.assertEqual(
            xxd.format_c_include(data, "eleven"),
            "unsigned char eleven[] = {\n"
            "  0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a\n"
            "};\n"
            "unsigned int eleven_len = 11;\n",
        )

    def test_exact_multiple_of_twelve_bytes_keeps_trailing_newline(self) -> None:
        data = bytes(range(12))
        self.assertEqual(
            xxd.format_c_include(data, "twelve"),
            "unsigned char twelve[] = {\n"
            "  0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b\n"
            "};\n"
            "unsigned int twelve_len = 12;\n",
        )

    def test_multiline_boundaries(self) -> None:
        data_13 = bytes(range(13))
        self.assertEqual(
            xxd.format_c_include(data_13, "thirteen"),
            "unsigned char thirteen[] = {\n"
            "  0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,\n"
            "  0x0c\n"
            "};\n"
            "unsigned int thirteen_len = 13;\n",
        )

        data_24 = bytes(range(24))
        self.assertEqual(
            xxd.format_c_include(data_24, "twenty_four"),
            "unsigned char twenty_four[] = {\n"
            "  0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,\n"
            "  0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17\n"
            "};\n"
            "unsigned int twenty_four_len = 24;\n",
        )

    def test_all_256_byte_values(self) -> None:
        data = bytes(range(256))
        rendered = xxd.format_c_include(data, "all_bytes")
        self.assertTrue(rendered.startswith("unsigned char all_bytes[] = {\n  0x00, 0x01, "))
        self.assertIn("0xfe, 0xff\n};\nunsigned int all_bytes_len = 256;\n", rendered)

    def test_stdin_without_name_omits_wrapper(self) -> None:
        self.assertEqual(xxd.format_c_include(b"\xde\xad", None), "  0xde, 0xad\n")
        self.assertEqual(xxd.format_c_include(b"", None), "")

    def test_custom_cols_capitalize_and_upper_hex(self) -> None:
        self.assertEqual(
            xxd.format_c_include(b"\x01\xab\xcd\xef\x10", "demo", cols=4, capitalize=True, upper_hex=True),
            "unsigned char DEMO[] = {\n"
            "  0X01, 0XAB, 0XCD, 0XEF,\n"
            "  0X10\n"
            "};\n"
            "unsigned int DEMO_LEN = 5;\n",
        )

    def test_invalid_cols_rejected(self) -> None:
        for bad_cols in (0, -1):
            with self.subTest(cols=bad_cols), self.assertRaisesRegex(ValueError, "positive"):
                xxd.format_c_include(b"\x00", "x", cols=bad_cols)


class ReadInputBytesTest(unittest.TestCase):
    def test_rejects_oversized_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            sample = Path(tmp) / "big.bin"
            sample.write_bytes(b"0123456789")
            with self.assertRaisesRegex(ValueError, "maximum supported size"):
                xxd.read_input_bytes(str(sample), max_bytes=8)

    def test_accepts_exact_size_limit(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            sample = Path(tmp) / "exact.bin"
            sample.write_bytes(b"01234567")
            self.assertEqual(xxd.read_input_bytes(str(sample), max_bytes=8), b"01234567")


class CliAndSubprocessTest(unittest.TestCase):
    def test_file_to_file_truncates_existing_output(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            infile = Path(tmp) / "input.bin"
            outfile = Path(tmp) / "output.cpp"
            infile.write_bytes(b"\x01\x02")
            outfile.write_text("stale content that is much longer than the new output\n" * 5)

            result = subprocess.run(
                _xxd_command() + ["-i", "-n", "__donner_embedded_kSample", str(infile), str(outfile)],
                capture_output=True,
                text=True,
                timeout=test_timing.STALL_GUARD_SECONDS,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(
                outfile.read_text(encoding="utf-8"),
                "unsigned char __donner_embedded_kSample[] = {\n"
                "  0x01, 0x02\n"
                "};\n"
                "unsigned int __donner_embedded_kSample_len = 2;\n",
            )

    def test_stdin_to_stdout_with_and_without_name(self) -> None:
        without_name = subprocess.run(
            _xxd_command() + ["-i"],
            input=b"\xab\xcd",
            capture_output=True,
            timeout=test_timing.STALL_GUARD_SECONDS,
        )
        self.assertEqual(without_name.returncode, 0, without_name.stderr)
        self.assertEqual(without_name.stdout.decode("utf-8"), "  0xab, 0xcd\n")

        with_name = subprocess.run(
            _xxd_command() + ["-i", "-n", "custom_var", "-", "-"],
            input=b"\xab\xcd",
            capture_output=True,
            timeout=test_timing.STALL_GUARD_SECONDS,
        )
        self.assertEqual(with_name.returncode, 0, with_name.stderr)
        self.assertEqual(
            with_name.stdout.decode("utf-8"),
            "unsigned char custom_var[] = {\n  0xab, 0xcd\n};\nunsigned int custom_var_len = 2;\n",
        )

    def test_error_conditions_fail_closed(self) -> None:
        stderr = io.StringIO()
        with mock.patch("sys.stderr", stderr):
            with self.assertRaises(SystemExit) as missing_i:
                xxd.main(["input.bin"])
            self.assertNotEqual(missing_i.exception.code, 0)

            with self.assertRaises(SystemExit) as unknown_flag:
                xxd.main(["-i", "--unknown-flag"])
            self.assertNotEqual(unknown_flag.exception.code, 0)

        with tempfile.TemporaryDirectory() as tmp:
            sample = Path(tmp) / "sample.bin"
            sample.write_bytes(b"abc")
            for args in (
                ["-i", "-n", "", str(sample)],
                ["-i", "-c", "0", str(sample)],
                ["-i", str(Path(tmp) / "missing.bin")],
            ):
                err = io.StringIO()
                with self.subTest(args=args), mock.patch("sys.stderr", err):
                    self.assertEqual(xxd.main(args), 1)
                    self.assertIn("xxd:", err.getvalue())


class EmbedResourcesIntegrationTest(unittest.TestCase):
    def test_generate_handles_empty_and_twelve_byte_inputs(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            empty_src = root / "empty.bin"
            twelve_src = root / "twelve.bin"
            empty_src.write_bytes(b"")
            twelve_src.write_bytes(bytes(range(12)))
            out_dir = root / "out"

            embed_resources.generate(
                out_dir,
                "embedded.h",
                {"kEmpty": empty_src, "kTwelve": twelve_src},
            )

            self.assertEqual(
                (out_dir / "empty_bin.cpp").read_text(encoding="utf-8"),
                "unsigned char __donner_embedded_kEmpty[] = {\n"
                "};\n"
                "unsigned int __donner_embedded_kEmpty_len = 0;\n",
            )
            self.assertEqual(
                (out_dir / "twelve_bin.cpp").read_text(encoding="utf-8"),
                "unsigned char __donner_embedded_kTwelve[] = {\n"
                "  0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b\n"
                "};\n"
                "unsigned int __donner_embedded_kTwelve_len = 12;\n",
            )


if __name__ == "__main__":
    unittest.main()
