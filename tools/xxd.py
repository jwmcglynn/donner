#!/usr/bin/env python3
"""Convert binary files into C array definitions (first-party xxd -i replacement)."""

from __future__ import annotations

import argparse
from pathlib import Path
import sys
from typing import Sequence

MAX_INPUT_BYTES = 64 * 1024 * 1024


def _sanitize_char(ch: str, capitalize: bool) -> str:
    if ch.isascii() and ch.isalnum():
        return ch.upper() if capitalize else ch
    return "_"


def sanitize_identifier(name: str, *, capitalize: bool = False) -> str:
    """Sanitize a variable or path name into a C identifier matching `xxd -i`."""
    if not name:
        raise ValueError("Variable name must not be empty")
    prefix = "__" if (name[0].isascii() and name[0].isdigit()) else ""
    return prefix + "".join(_sanitize_char(ch, capitalize) for ch in name)


def format_hex_body(data: bytes, *, cols: int = 12, upper_hex: bool = False) -> str:
    """Format raw bytes as indented comma-separated C hex literal lines."""
    if cols < 1:
        raise ValueError("Column count must be positive")
    if not data:
        return ""
    fmt = "0X{:02X}" if upper_hex else "0x{:02x}"
    lines = [
        "  " + ", ".join(fmt.format(b) for b in data[offset : offset + cols])
        for offset in range(0, len(data), cols)
    ]
    return ",\n".join(lines) + "\n"


def format_c_include(
    data: bytes,
    variable_name: str | None = None,
    *,
    cols: int = 12,
    capitalize: bool = False,
    upper_hex: bool = False,
) -> str:
    """Format binary data in `xxd -i` C-include style."""
    if len(data) > MAX_INPUT_BYTES:
        raise ValueError(f"Input exceeds maximum supported size ({MAX_INPUT_BYTES} bytes)")
    body = format_hex_body(data, cols=cols, upper_hex=upper_hex)
    if variable_name is None:
        return body
    ident = sanitize_identifier(variable_name, capitalize=capitalize)
    len_suffix = "LEN" if capitalize else "len"
    return (
        f"unsigned char {ident}[] = {{\n"
        f"{body}"
        f"}};\n"
        f"unsigned int {ident}_{len_suffix} = {len(data)};\n"
    )


def read_input_bytes(infile: str, *, max_bytes: int = MAX_INPUT_BYTES) -> bytes:
    """Read up to `max_bytes` from a file path or stdin (`-`), failing closed if larger."""
    if infile == "-":
        data = sys.stdin.buffer.read(max_bytes + 1)
    else:
        with Path(infile).open("rb") as stream:
            data = stream.read(max_bytes + 1)
    if len(data) > max_bytes:
        raise ValueError(f"Input exceeds maximum supported size ({max_bytes} bytes)")
    return data


def write_output_text(outfile: str, content: str) -> None:
    """Write generated C source to stdout (`-`) or truncate and write to `outfile`."""
    if outfile == "-":
        sys.stdout.write(content)
        return
    Path(outfile).write_text(content, encoding="utf-8")


def build_parser() -> argparse.ArgumentParser:
    """Build the CLI argument parser for the `xxd -i` subset."""
    parser = argparse.ArgumentParser(
        prog="xxd",
        description="Convert a binary file into a C array definition (xxd -i replacement).",
    )
    parser.add_argument(
        "-i",
        "--include",
        action="store_true",
        help="Output in C include file style.",
    )
    parser.add_argument(
        "-n",
        "--name",
        dest="variable_name",
        default=None,
        help="Override the C variable name.",
    )
    parser.add_argument(
        "-c",
        "--cols",
        type=int,
        default=12,
        help="Octets per line in C include output (default: 12).",
    )
    parser.add_argument(
        "-C",
        "--capitalize",
        action="store_true",
        help="Capitalize variable name and _LEN suffix.",
    )
    parser.add_argument(
        "-u",
        "--upper",
        action="store_true",
        help="Emit uppercase hex digits.",
    )
    parser.add_argument(
        "infile",
        nargs="?",
        default="-",
        help="Input file path, or '-' for stdin.",
    )
    parser.add_argument(
        "outfile",
        nargs="?",
        default="-",
        help="Output file path, or '-' for stdout.",
    )
    return parser


def _resolve_variable_name(args: argparse.Namespace) -> str | None:
    if args.variable_name is not None:
        return args.variable_name
    if args.infile == "-":
        return None
    return args.infile


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if not args.include:
        parser.error("Only C include mode (-i) is supported")

    try:
        data = read_input_bytes(args.infile)
        output = format_c_include(
            data,
            _resolve_variable_name(args),
            cols=args.cols,
            capitalize=args.capitalize,
            upper_hex=args.upper,
        )
        write_output_text(args.outfile, output)
    except (OSError, ValueError) as exc:
        print(f"xxd: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
