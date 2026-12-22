#!/usr/bin/env python3
"""Unit tests for the native linked-symbols checker, over synthetic executables."""

from __future__ import annotations

import contextlib
import io
import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import native_linked_symbols as symbols  # noqa: E402  (sibling module, path set just above)

SHT_SYMTAB = 2
SHT_STRTAB = 3
SHT_DYNSYM = 11
SHN_UNDEF = 0
STB_GLOBAL = 1
STT_OBJECT = 1
STT_FUNC = 2
STT_SECTION = 3
STT_FILE = 4
LC_UUID = 0x1B
LC_SYMTAB = 0x2
N_UNDF = 0x0
N_SECT = 0x0E
N_EXT = 0x01
N_STAB = 0x20


def elf_with_symbols(
    entries: list[tuple[str, int, int]],
    section_type: int = SHT_SYMTAB,
    extended_count: bool = False,
) -> bytes:
    """Builds a minimal little-endian ELF64 file with one symbol table and string table.

    Each entry is (name, st_info, st_shndx).
    """
    strtab = bytearray(b"\x00")
    symtab = bytearray(24)  # Null symbol 0.
    for name, st_info, st_shndx in entries:
        name_offset = len(strtab)
        strtab.extend(name.encode("utf-8") + b"\x00")
        symtab.extend(struct.pack("<IBBHQQ", name_offset, st_info, 0, st_shndx, 0x1000, 16))

    header_size = 64
    section_count = 3  # null, strtab, symtab
    section_headers_offset = header_size
    strtab_offset = section_headers_offset + section_count * 64
    symtab_offset = strtab_offset + len(strtab)

    null_shdr = (
        struct.pack("<IIQQQQIIQQ", 0, 0, 0, 0, 0, section_count, 0, 0, 0, 0)
        if extended_count
        else bytes(64)
    )
    strtab_shdr = struct.pack(
        "<IIQQQQIIQQ", 0, SHT_STRTAB, 0, 0, strtab_offset, len(strtab), 0, 0, 1, 0
    )
    symtab_shdr = struct.pack(
        "<IIQQQQIIQQ", 0, section_type, 0, 0, symtab_offset, len(symtab), 1, 0, 8, 24
    )

    header = bytearray(64)
    header[:4] = b"\x7fELF"
    header[4] = 2  # 64-bit
    header[5] = 1  # little-endian
    struct.pack_into("<Q", header, 0x28, section_headers_offset)
    struct.pack_into("<HH", header, 0x3A, 64, 0 if extended_count else section_count)

    return bytes(header) + null_shdr + strtab_shdr + symtab_shdr + bytes(strtab) + bytes(symtab)


def macho_with_symbols(entries: list[tuple[str, int]]) -> bytes:
    """Builds a minimal thin Mach-O 64 file with an LC_UUID and LC_SYMTAB command.

    Each entry is (name, n_type).
    """
    strtab = bytearray(b"\x00")
    symtab = bytearray()
    for name, n_type in entries:
        name_offset = len(strtab)
        strtab.extend(name.encode("utf-8") + b"\x00")
        symtab.extend(struct.pack("<IBBHQ", name_offset, n_type, 1, 0, 0x1000))

    uuid_cmd = struct.pack("<II16s", LC_UUID, 24, bytes(16))
    commands_size = len(uuid_cmd) + 24
    symoff = 32 + commands_size
    stroff = symoff + len(symtab)
    symtab_cmd = struct.pack("<IIIIII", LC_SYMTAB, 24, symoff, len(entries), stroff, len(strtab))
    header = struct.pack("<IiiIIIII", 0xFEEDFACF, 0x0100000C, 0, 2, 2, commands_size, 0, 0)
    return header + uuid_cmd + symtab_cmd + bytes(symtab) + bytes(strtab)


class ReadElfSymbolsTest(unittest.TestCase):
    def test_reads_defined_symbols_and_ignores_undefined_section_and_file_entries(self):
        binary = elf_with_symbols([
            ("_ZN6donner3svg8Renderer4drawEv", STT_FUNC, 1),
            ("puts", STT_FUNC, SHN_UNDEF),
            (".text", STT_SECTION, 1),
            ("Renderer.cc", STT_FILE, 0xFFF1),
        ])
        self.assertEqual(
            symbols.read_elf_defined_symbols(binary),
            {"_ZN6donner3svg8Renderer4drawEv"},
        )

    def test_reads_extended_section_counts_and_rejects_dynsym_only_or_local_stripped_elf(self):
        binary = elf_with_symbols(
            [("_ZN6donner3svg11SVGDocumentD2Ev", STT_FUNC, 1)],
            section_type=SHT_SYMTAB,
            extended_count=True,
        )
        self.assertEqual(
            symbols.read_elf_defined_symbols(binary),
            {"_ZN6donner3svg11SVGDocumentD2Ev"},
        )

        dynsym_only = elf_with_symbols(
            [("stdout", (STB_GLOBAL << 4) | STT_OBJECT, 1)],
            section_type=SHT_DYNSYM,
        )
        with self.assertRaisesRegex(ValueError, "no .symtab section"):
            symbols.read_elf_defined_symbols(dynsym_only)

        globals_only = elf_with_symbols(
            [("main", (STB_GLOBAL << 4) | STT_FUNC, 1)],
            section_type=SHT_SYMTAB,
        )
        with self.assertRaisesRegex(ValueError, "no local defined symbols"):
            symbols.read_elf_defined_symbols(globals_only)

        objects_only = elf_with_symbols(
            [("kConstant", STT_OBJECT, 1)],
            section_type=SHT_SYMTAB,
        )
        with self.assertRaisesRegex(ValueError, "no defined function symbols"):
            symbols.read_elf_defined_symbols(objects_only)

    def test_refuses_32_bit_or_truncated_elf(self):
        thirty_two_bit = bytearray(elf_with_symbols([("main", STT_FUNC, 1)]))
        thirty_two_bit[4] = 1
        with self.assertRaisesRegex(ValueError, "64-bit little-endian"):
            symbols.read_elf_defined_symbols(bytes(thirty_two_bit))
        with self.assertRaisesRegex(ValueError, "truncated"):
            symbols.read_elf_defined_symbols(bytes(thirty_two_bit[:40]))


class ReadMachOSymbolsTest(unittest.TestCase):
    def test_reads_section_defined_symbols_and_ignores_undef_and_stab(self):
        binary = macho_with_symbols([
            ("__ZN6donner3svg8Renderer4drawEv", N_SECT),
            ("_printf", N_UNDF),
            ("debug_stab_entry", N_STAB | N_SECT),
        ])
        self.assertEqual(
            symbols.read_macho_defined_symbols(binary),
            {"__ZN6donner3svg8Renderer4drawEv"},
        )

    def test_refuses_truncated_or_local_stripped_macho_tables(self):
        binary = macho_with_symbols([("_main", N_SECT)])
        with self.assertRaisesRegex(ValueError, "truncated"):
            symbols.read_macho_defined_symbols(binary[:-4])

        globals_only = macho_with_symbols([("__mh_execute_header", N_SECT | N_EXT)])
        with self.assertRaisesRegex(ValueError, "no local defined symbols"):
            symbols.read_macho_defined_symbols(globals_only)


class CliTest(unittest.TestCase):
    def _run_cli(self, argv: list[str]) -> tuple[int, str, str]:
        out = io.StringIO()
        err = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = symbols.main(argv)
        return code, out.getvalue(), err.getvalue()

    def test_passes_when_forbidden_symbols_are_absent_and_enforces_per_product_rules(self):
        with tempfile.TemporaryDirectory() as directory:
            svg_to_png = Path(directory) / "svg_to_png"
            donner_svg = Path(directory) / "donner_svg"
            svg_to_png.write_bytes(
                elf_with_symbols([
                    ("_ZN6donner3svg6parser15AttributeParser21ReapplyTypedAttributeEv", STT_FUNC, 1),
                    ("_ZN6donner3svg8Renderer4drawEv", STT_FUNC, 1),
                ])
            )
            donner_svg.write_bytes(
                macho_with_symbols([
                    ("__ZN6donner3svg11SVGDocument13insertElementEv", N_SECT),
                ])
            )
            code, out, err = self._run_cli([
                f"--product=svg_to_png={svg_to_png}",
                f"--product=donner_svg={donner_svg}",
                "--forbid=11SVGDocument19setElementAttribute",
                "--forbid-in=svg_to_png=11SVGDocument13insertElement",
                "--forbid-in=svg_to_png=3svg12_GLOBAL__N_121ReapplyTypedAttribute",
            ])
            self.assertEqual(code, 0, err)
            self.assertEqual(err, "")
            self.assertIn("product=svg_to_png defined_symbols=2 checked_patterns=3 matched_patterns=0", out)
            self.assertIn("product=donner_svg defined_symbols=1 checked_patterns=1 matched_patterns=0", out)

    def test_fails_when_product_links_forbidden_symbol(self):
        with tempfile.TemporaryDirectory() as directory:
            svg_to_png = Path(directory) / "svg_to_png"
            svg_to_png.write_bytes(
                elf_with_symbols([
                    ("_ZN6donner3svg12_GLOBAL__N_121ReapplyTypedAttributeEv", STT_FUNC, 1),
                ])
            )
            code, _, err = self._run_cli([
                f"--product=svg_to_png={svg_to_png}",
                "--forbid-in=svg_to_png=3svg12_GLOBAL__N_121ReapplyTypedAttribute",
            ])
            self.assertEqual(code, 1)
            self.assertIn("svg_to_png: links forbidden symbol pattern", err)
            self.assertIn("_ZN6donner3svg12_GLOBAL__N_121ReapplyTypedAttributeEv", err)

    def test_fails_closed_on_stripped_or_invalid_inputs(self):
        with tempfile.TemporaryDirectory() as directory:
            stripped = Path(directory) / "stripped"
            stripped.write_bytes(elf_with_symbols([("puts", STT_FUNC, SHN_UNDEF)]))
            code, _, err = self._run_cli([
                f"--product=stripped={stripped}",
                "--forbid=insertNode",
            ])
            self.assertEqual(code, 2)
            self.assertIn("unstripped symbol table required", err)

            dynsym_stripped = Path(directory) / "dynsym_stripped"
            dynsym_stripped.write_bytes(
                elf_with_symbols(
                    [("stdout", (STB_GLOBAL << 4) | STT_OBJECT, 1)],
                    section_type=SHT_DYNSYM,
                )
            )
            code, _, err = self._run_cli([
                f"--product=dynsym_stripped={dynsym_stripped}",
                "--forbid=insertNode",
            ])
            self.assertEqual(code, 2)
            self.assertIn("no .symtab section", err)

            fat = Path(directory) / "fat"
            fat.write_bytes(struct.pack(">I", 0xCAFEBABE) + bytes(32))
            code, _, err = self._run_cli([
                f"--product=fat={fat}",
                "--forbid=insertNode",
            ])
            self.assertEqual(code, 2)
            self.assertIn("universal Mach-O", err)

            code, _, err = self._run_cli([
                f"--product=stripped={stripped}",
                "--forbid-in=unknown=insertNode",
            ])
            self.assertEqual(code, 2)
            self.assertIn("unknown product", err)


if __name__ == "__main__":
    unittest.main()
