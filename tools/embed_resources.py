#!/usr/bin/env python3
"""Embed resources into C++ source and header files."""

from __future__ import annotations

import argparse
from pathlib import Path
import re
from typing import Dict, Iterable, List, Mapping, Sequence, Tuple


_IDENTIFIER_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")


def _sanitize_filename(name: str) -> str:
    return "".join(ch if ch.isalnum() else "_" for ch in name)


def _validate_identifier(variable: str) -> None:
    if not _IDENTIFIER_RE.fullmatch(variable):
        raise ValueError(f"Invalid C++ identifier: {variable!r}")


def _write_cpp(out: Path, variable: str, data: bytes) -> None:
    """
    Write binary data as a C++ array to a file.

    Args:
        out (Path): The output file path where the C++ code will be written
        variable (str): The variable name to use in the generated C++ code
        data (bytes): The binary data to embed in the C++ file
    """
    _validate_identifier(variable)
    lines = [
        "  " + ", ".join(f"0x{b:02x}" for b in data[offset : offset + 12])
        for offset in range(0, len(data), 12)
    ]
    body = (",\n".join(lines) + "\n") if lines else ""
    content = (
        f"unsigned char __donner_embedded_{variable}[] = {{\n"
        f"{body}"
        f"}};\n"
        f"unsigned int __donner_embedded_{variable}_len = {len(data)};\n"
    )
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(content, encoding="utf-8")


def _write_header(out: Path, variables: Iterable[str]) -> None:
    """
    Writes a C++ header file that declares external variables for embedded resources.

    For each variable in the input sequence, this function generates declarations for:
    - An external unsigned char array containing the embedded resource data
    - An external unsigned int with the length of the data
    - A std::span wrapper inside the donner::embedded namespace

    Args:
        out (Path): The output path where the header file will be written
        variables (Iterable[str]): Variable names to expose in the header
    """
    content = "#pragma once\n\n#include <span>\n\n"
    for var in variables:
        _validate_identifier(var)
        content += f"extern unsigned char __donner_embedded_{var}[];\n"
        content += f"extern unsigned int __donner_embedded_{var}_len;\n\n"
        content += "namespace donner::embedded {\n"
        content += (
            f"inline const std::span<const unsigned char> {var}("
            f"__donner_embedded_{var}, __donner_embedded_{var}_len);\n"
        )
        content += "}  // namespace donner::embedded\n\n"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(content, encoding="utf-8")


def generate(out_dir: Path, header_name: str, resources: Mapping[str, Path]) -> None:
    """
    Generate C++ source files for embedding binary resources and a corresponding header file.
    This function creates a directory structure and generates C++ files that contain the binary
    resources as arrays, along with a header file that declares these arrays.

    Args:
        out_dir (Path): The output directory where the generated files will be placed.
        header_name (str): The name of the header file to generate.
        resources (Mapping[str, Path]): A mapping from variable names to file paths.
                                        Each file path will be read and embedded as a binary array
                                        in a separate .cpp file, with the variable name as specified.
    """
    out_dir.mkdir(parents=True, exist_ok=True)
    for var, path in resources.items():
        data = path.read_bytes()
        cpp = out_dir / f"{_sanitize_filename(path.name)}.cpp"
        _write_cpp(cpp, var, data)
    header = out_dir / header_name
    _write_header(header, resources.keys())


def generate_explicit(
    header_out: Path,
    cpp_outputs: Sequence[Path],
    resources: Sequence[Tuple[str, Path]],
) -> None:
    """Generate a C++ header and explicit per-resource .cpp files."""
    if len(cpp_outputs) != len(resources):
        raise ValueError(
            f"Expected {len(resources)} --cpp-out paths, got {len(cpp_outputs)}"
        )
    for (var, path), cpp_out in zip(resources, cpp_outputs):
        _write_cpp(cpp_out, var, path.read_bytes())
    _write_header(header_out, [var for var, _ in resources])


def _parse_resource_specs(specs: Sequence[str]) -> List[Tuple[str, Path]]:
    parsed: List[Tuple[str, Path]] = []
    seen: set[str] = set()
    for item in specs:
        if "=" not in item:
            raise ValueError(f"Invalid resource spec: {item}")
        var, src = item.split("=", 1)
        _validate_identifier(var)
        if var in seen:
            raise ValueError(f"Duplicate variable name: {var}")
        seen.add(var)
        parsed.append((var, Path(src)))
    return parsed


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Embed resource files into C++ source and header files."
    )
    parser.add_argument(
        "--out",
        type=Path,
        help="Output directory (derives .cpp filenames from input basenames).",
    )
    parser.add_argument(
        "--header",
        required=True,
        help="Header filename inside --out, or explicit header path when --out is omitted.",
    )
    parser.add_argument(
        "--cpp-out",
        action="append",
        type=Path,
        default=[],
        help="Explicit .cpp output path matching each resource argument 1:1.",
    )
    parser.add_argument("resources", nargs="+")
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = _build_parser()
    args = parser.parse_args(argv)

    try:
        parsed = _parse_resource_specs(args.resources)
    except ValueError as err:
        parser.error(str(err))

    if args.out is not None and args.cpp_out:
        parser.error("--out cannot be combined with --cpp-out")

    if args.out is not None:
        res_map: Dict[str, Path] = dict(parsed)
        generate(args.out, args.header, res_map)
        return 0

    if not args.cpp_out:
        parser.error("Either --out or --cpp-out must be specified")

    try:
        generate_explicit(Path(args.header), args.cpp_out, parsed)
    except ValueError as err:
        parser.error(str(err))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
