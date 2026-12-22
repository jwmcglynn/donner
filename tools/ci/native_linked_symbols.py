#!/usr/bin/env python3
"""Checks that shipped native executables do not link forbidden defined symbols.

Reads the unstripped defined symbol table directly from 64-bit little-endian ELF (`.symtab`) and
thin 64-bit little-endian Mach-O (`LC_SYMTAB`) executables without external binary tools. Stripped
executables (including `.dynsym`-only ELF binaries or local-stripped binaries) fail closed so the
check cannot pass vacuously.

Usage:
  native_linked_symbols.py --product NAME=PATH ... [--forbid SUBSTRING ...]
      [--forbid-in NAME=SUBSTRING ...]
"""

from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

ELF_MAGIC = b"\x7fELF"
MACHO_MAGIC_64 = 0xFEEDFACF
MACHO_FAT_MAGICS = (0xCAFEBABE, 0xCAFEBABF)

SHT_SYMTAB = 2
SHT_STRTAB = 3
SHN_UNDEF = 0
STB_LOCAL = 0
STT_FUNC = 2
STT_SECTION = 3
STT_FILE = 4

LC_SYMTAB = 0x2
N_STAB = 0xE0
N_TYPE = 0x0E
N_SECT = 0x0E
N_EXT = 0x01


def _unpack(fmt: str, data: bytes, offset: int) -> tuple:
    end = offset + struct.calcsize(fmt)
    if offset < 0 or end > len(data):
        raise ValueError(f"truncated executable header at byte {offset}")
    return struct.unpack_from(fmt, data, offset)


def _extract_cstring(table: bytes, offset: int, kind: str) -> str:
    if offset < 0 or offset >= len(table):
        raise ValueError(f"{kind} string offset {offset} out of range ({len(table)} bytes)")
    end = table.find(0, offset)
    if end < 0:
        raise ValueError(f"unterminated {kind} symbol name at offset {offset}")
    return table[offset:end].decode("utf-8", "replace")


def _read_elf_section_headers(data: bytes) -> list[tuple]:
    if len(data) < 64:
        raise ValueError("truncated ELF header")
    if data[4] != 2 or data[5] != 1:
        raise ValueError("only 64-bit little-endian ELF executables are supported")
    (section_offset,) = _unpack("<Q", data, 0x28)
    entry_size, section_count = _unpack("<HH", data, 0x3A)
    if section_offset == 0:
        raise ValueError("ELF executable has no section headers")
    if entry_size != 64:
        raise ValueError(f"unexpected ELF section header size {entry_size}")
    if section_count == 0:
        (section_count,) = _unpack("<Q", data, section_offset + 0x20)
    return [_unpack("<IIQQQQIIQQ", data, section_offset + i * entry_size) for i in range(section_count)]


def _read_elf_strtab(data: bytes, sections: list[tuple], sh_link: int) -> bytes:
    if sh_link == 0 or sh_link >= len(sections):
        raise ValueError(f"invalid ELF symbol string-table link {sh_link}")
    _, str_type, _, _, str_offset, str_size, _, _, _, _ = sections[sh_link]
    if str_type != SHT_STRTAB or str_offset + str_size > len(data):
        raise ValueError("invalid or truncated ELF string table section")
    return data[str_offset : str_offset + str_size]


def _collect_elf_symtab_entries(
    data: bytes, sh_offset: int, sh_size: int, sh_entsize: int, strtab: bytes, symbols: set[str]
) -> tuple[bool, bool]:
    if sh_entsize != 24 or sh_size % 24 != 0:
        raise ValueError(f"unexpected ELF symbol entry size {sh_entsize} (section size {sh_size})")
    if sh_offset + sh_size > len(data):
        raise ValueError("truncated ELF symbol table section")
    has_defined_func = False
    has_local_defined = False
    for sym_offset in range(sh_offset, sh_offset + sh_size, 24):
        st_name, st_info, _, st_shndx, _, _ = _unpack("<IBBHQQ", data, sym_offset)
        st_type = st_info & 0x0F
        st_bind = st_info >> 4
        if st_shndx == SHN_UNDEF or st_type in (STT_SECTION, STT_FILE):
            continue
        name = _extract_cstring(strtab, st_name, "ELF")
        if name:
            symbols.add(name)
            has_defined_func |= st_type == STT_FUNC
            has_local_defined |= st_bind == STB_LOCAL
    return has_defined_func, has_local_defined


def read_elf_defined_symbols(data: bytes) -> set[str]:
    """Returns defined non-section, non-file `.symtab` symbol names from an unstripped ELF64 file."""
    sections = _read_elf_section_headers(data)
    symbols: set[str] = set()
    found_symtab = False
    has_defined_func = False
    has_local_defined = False
    for _, sh_type, _, _, sh_offset, sh_size, sh_link, _, _, sh_entsize in sections:
        if sh_type != SHT_SYMTAB:
            continue
        found_symtab = True
        strtab = _read_elf_strtab(data, sections, sh_link)
        sec_func, sec_local = _collect_elf_symtab_entries(
            data, sh_offset, sh_size, sh_entsize, strtab, symbols
        )
        has_defined_func = has_defined_func or sec_func
        has_local_defined = has_local_defined or sec_local
    if not found_symtab:
        raise ValueError("ELF executable has no .symtab section; unstripped symbol table required")
    if not symbols or not has_defined_func:
        raise ValueError(
            "ELF .symtab has no defined function symbols; unstripped symbol table required"
        )
    if not has_local_defined:
        raise ValueError(
            "ELF .symtab has no local defined symbols; unstripped symbol table required"
        )
    return symbols


def _collect_macho_symtab_command(
    data: bytes, offset: int, command_size: int, symbols: set[str]
) -> bool:
    if command_size < 24:
        raise ValueError(f"truncated Mach-O LC_SYMTAB command at byte {offset}")
    _, _, symoff, nsyms, stroff, strsize = _unpack("<IIIIII", data, offset)
    if symoff + nsyms * 16 > len(data) or stroff + strsize > len(data):
        raise ValueError("truncated Mach-O symbol or string table")
    strtab = data[stroff : stroff + strsize]
    has_local_defined = False
    for index in range(nsyms):
        n_strx, n_type, _, _, _ = _unpack("<IBBHQ", data, symoff + index * 16)
        if n_type & N_STAB or (n_type & N_TYPE) != N_SECT:
            continue
        name = _extract_cstring(strtab, n_strx, "Mach-O")
        if name:
            symbols.add(name)
            has_local_defined |= (n_type & N_EXT) == 0
    return has_local_defined


def read_macho_defined_symbols(data: bytes) -> set[str]:
    """Returns section-defined non-STAB symbol names from an unstripped thin Mach-O 64 file."""
    _, _, _, _, command_count, _, _, _ = _unpack("<IiiIIIII", data, 0)
    offset = 32
    symbols: set[str] = set()
    found_symtab = False
    has_local_defined = False
    for _ in range(command_count):
        command, command_size = _unpack("<II", data, offset)
        if command_size < 8 or offset + command_size > len(data):
            raise ValueError(f"malformed Mach-O load command at byte {offset}")
        if command == LC_SYMTAB:
            found_symtab = True
            sec_local = _collect_macho_symtab_command(data, offset, command_size, symbols)
            has_local_defined = has_local_defined or sec_local
        offset += command_size
    if not found_symtab or not symbols:
        raise ValueError(
            "Mach-O executable has no defined symbols; unstripped symbol table required"
        )
    if not has_local_defined:
        raise ValueError(
            "Mach-O LC_SYMTAB has no local defined symbols; unstripped symbol table required"
        )
    return symbols


def _decode_executable_symbols(path: Path, data: bytes) -> set[str]:
    if data[:4] == ELF_MAGIC:
        return read_elf_defined_symbols(data)
    if len(data) >= 4:
        (magic,) = struct.unpack_from("<I", data, 0)
        if magic == MACHO_MAGIC_64:
            return read_macho_defined_symbols(data)
        (big_endian_magic,) = struct.unpack_from(">I", data, 0)
        if big_endian_magic in MACHO_FAT_MAGICS:
            raise ValueError(f"{path}: universal Mach-O files are not inspected; build one arch")
    raise ValueError(f"{path}: not a 64-bit ELF or Mach-O executable")


def read_defined_symbols(path: Path) -> set[str]:
    """Reads defined symbols from an ELF64 or Mach-O 64 executable, failing closed if stripped."""
    symbols = _decode_executable_symbols(path, path.read_bytes())
    if not symbols:
        raise ValueError(
            f"{path}: executable has no defined symbols; unstripped symbol table required"
        )
    return symbols


def _unique_pairs(values: list[str], label: str) -> dict[str, str]:
    result: dict[str, str] = {}
    for value in values:
        name, separator, rest = value.partition("=")
        if not separator or not name or not rest:
            raise ValueError(f"--{label} expects NAME=VALUE, got {value!r}")
        if name in result:
            raise ValueError(f"--{label} names {name!r} more than once")
        result[name] = rest
    return result


def _multi_pairs(values: list[str], label: str) -> dict[str, list[str]]:
    result: dict[str, list[str]] = {}
    for value in values:
        name, separator, rest = value.partition("=")
        if not separator or not name or not rest:
            raise ValueError(f"--{label} expects NAME=VALUE, got {value!r}")
        result.setdefault(name, []).append(rest)
    return result


def _format_symbol_failure(name: str, pattern: str, matches: list[str]) -> str:
    sample = ", ".join(matches[:3])
    extra = f" (+{len(matches) - 3} more)" if len(matches) > 3 else ""
    return f"{name}: links forbidden symbol pattern {pattern!r}: {sample}{extra}"


def _check_single_product(name: str, path: Path, patterns: list[str]) -> list[str]:
    if not patterns:
        raise ValueError(f"no forbidden symbol patterns configured for product {name!r}")
    symbols = sorted(read_defined_symbols(path))
    failures: list[str] = []
    for pattern in patterns:
        matches = [symbol for symbol in symbols if pattern in symbol]
        if matches:
            failures.append(_format_symbol_failure(name, pattern, matches))
    print(
        f"native-linked-symbols product={name} defined_symbols={len(symbols)} "
        f"checked_patterns={len(patterns)} matched_patterns={len(failures)}"
    )
    return failures


def check(
    products: dict[str, Path],
    forbidden: list[str],
    forbidden_by_product: dict[str, list[str]] | None = None,
) -> list[str]:
    """Checks every product for forbidden symbol substrings and returns failure messages."""
    per_product = forbidden_by_product or {}
    unknown = sorted(set(per_product) - set(products))
    if unknown:
        raise ValueError(f"--forbid-in names unknown product(s): {', '.join(unknown)}")

    failures: list[str] = []
    for name in sorted(products):
        patterns = list(dict.fromkeys([*forbidden, *per_product.get(name, [])]))
        failures.extend(_check_single_product(name, products[name], patterns))
    return failures


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--product", action="append", default=[], metavar="NAME=PATH")
    parser.add_argument("--forbid", action="append", default=[], metavar="SUBSTRING")
    parser.add_argument("--forbid-in", action="append", default=[], metavar="NAME=SUBSTRING")
    args = parser.parse_args(argv)
    try:
        products = {
            name: Path(path) for name, path in _unique_pairs(args.product, "product").items()
        }
        if not products:
            raise ValueError("no --product to inspect")
        if any(not pattern for pattern in args.forbid):
            raise ValueError("--forbid pattern must not be empty")
        forbidden_by_product = _multi_pairs(args.forbid_in, "forbid-in")
        failures = check(products, list(args.forbid), forbidden_by_product)
    except (OSError, ValueError) as error:
        print(f"native linked-symbols check failed: {error}", file=sys.stderr)
        return 2
    for failure in failures:
        print(failure, file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
