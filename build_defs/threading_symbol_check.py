#!/usr/bin/env python3
"""Lists the threading symbols that Donner's own objects reference.

Run by `threading_symbol_check_test` (build_defs/threading_symbol_check.bzl) as a build action.
Each positional argument is `OWNER=ARCHIVE`, a static library of a //donner/... C++ library.

The undefined symbols of every object come from the C++ toolchain's `nm`, demangled, together
with the functions it defines that match a THREAD_CREATION rule, such as a `std::async` instance.
An object with none matching FORBIDDEN passes. For one that has some, the toolchain's `objdump`
relocations name the function that references each symbol, and each reference is a finding
unless an allow-list entry covers it:

- A standard-library function defined in the object (a template instance such as
  `std::lock_guard<std::mutex>`) that references a forbidden symbol is itself forbidden, so the
  finding names the Donner function that uses it rather than the library template.
- A forbidden symbol that no function references (a reference from data) is a finding of its own.

The allow list is a JSON object. Each key names an entry, which has a `reason`, the `functions`
it applies to (exact qualified names, without parameters) and the FORBIDDEN `rules` it allows
those functions to reference. No entry may allow a THREAD_CREATION rule: starting a thread
through `pthread_create`, `std::thread`, `std::jthread` or `std::async` is always a finding. An
entry that allows nothing is reported too, so the list stays exact. The report names each
finding's library, object, function and symbol, and starts with `PASS` when there is none.
"""

from __future__ import annotations

import argparse
import json
import re
import shutil
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

# Thread creation (including std::async, which may start a thread), once flags, condition
# variables, mutexes, static-local guards, atomic wait and notify, and the Emscripten futex.
# libstdc++ inlines its mutex, once and condition-variable types into the pthread calls; libc++
# keeps them behind std:: entry points, so a demangled name that mentions one of those types
# anywhere, such as `std::lock_guard<std::mutex>`, matches.
# C names allow the leading underscore of Mach-O.
FORBIDDEN = {
    "pthread_create": r"^_?pthread_create$",
    "pthread_once": r"^_?pthread_once$",
    "pthread_cond_*": r"^_?pthread_cond_\w+$",
    "pthread_mutex_*": r"^_?pthread_mutex_\w+$",
    "__cxa_guard_*": r"^_?__cxa_guard_(acquire|release|abort)$",
    "emscripten_futex_*": r"^_?emscripten_futex_(wait|wake)$",
    "std::thread": (
        r"\bstd::(__[0-9]+::)?thread\b|"
        r"\bstd::(__[0-9]+::)?__thread_(proxy|struct|specific_ptr|local_data)\b"),
    "std::jthread": r"\bstd::(__[0-9]+::)?jthread\b",
    "std::async": (
        r"\bstd::(__[0-9]+::)?async\b|\bstd::__future_base::_(Async_state\w*|Deferred_state)\b|"
        r"\bstd::(__[0-9]+::)?__(async_assoc_state|deferred_assoc_state|async_func|"
        r"make_async_assoc_state|make_deferred_assoc_state)\b"),
    "std::condition_variable": r"\bstd::(__[0-9]+::)?(_V2::)?condition_variable(_any)?\b",
    "std::mutex": (
        r"\bstd::(__[0-9]+::)?(recursive_|timed_|recursive_timed_|shared_|shared_timed_)?mutex\b"),
    "std::call_once": r"\bstd::(__[0-9]+::)?(__call_once|call_once)\b",
    "atomic wait and notify": (
        r"\bstd::(__[0-9]+::)?(__cxx_atomic_(notify|wait)|__libcpp_atomic_(monitor|wait)|"
        r"__atomic_(notify|wait))|\bstd::__detail::__(platform_(wait|notify)|waiter_pool)"
    ),
}
_PATTERNS = [(name, re.compile(pattern)) for name, pattern in FORBIDDEN.items()]
# Rules that start a thread. The allow list never covers them, and a function an object defines
# that matches one (a template instance) is collected even when the object references no
# undefined symbol of its own.
THREAD_CREATION = frozenset({"pthread_create", "std::thread", "std::jthread", "std::async"})

# nm: `Member.o:` (llvm-nm, GNU nm) or `lib.a(Member.o):` (Darwin), then `  U symbol` lines for
# undefined symbols (`w` when weak) and `<address> T symbol` lines for defined functions (`t`
# local, `W` weak).
_NM_MEMBER = re.compile(r"^(?:.*\()?(?P<member>[^()/\s]+?)\)?:$")
_NM_UNDEFINED = re.compile(r"^\s+[Uw] (?P<symbol>.+)$")
_NM_DEFINED_FUNCTION = re.compile(r"^(?P<addr>[0-9a-fA-F]+) [TtW] (?P<symbol>.+)$")
_MACH_O_TEMP_LABEL = re.compile(r"^ltmp\d+$")
# objdump: `lib.a(Member.o):  file format ...`, `<address> <function>:` and relocation lines.
_OD_MEMBER = re.compile(r"^(?:.*\()?(?P<member>[^()/\s]+?)\)?:\s+file format")
_OD_FUNCTION = re.compile(r"^(?P<addr>[0-9a-f]+) <(?P<function>.+)>:$")
_OD_RELOCATION = re.compile(
    r"^\s+[0-9a-f]+:\s+(?:R_|ARM64_RELOC_|X86_64_RELOC_)\w+\s+(?P<symbol>.+?)"
    r"(?:[+-](?:0x[0-9a-f]+|\d+))?$")


def forbidden_rules(symbol: str) -> set[str]:
    """Returns the FORBIDDEN entries that `symbol` matches."""
    return {name for name, pattern in _PATTERNS if pattern.search(symbol)}


_DEPTH = {"<": 1, "[": 1, ">": -1, "]": -1}


def qualified_name(signature: str) -> str:
    """Returns the qualified function name of a demangled signature, without return type."""
    depth = 0
    start = 0
    for index, char in enumerate(signature):
        depth += _DEPTH.get(char, 0)
        if depth != 0:
            continue
        if char == "(":
            return signature[start:index]
        if char == " ":
            start = index + 1
    return signature[start:]


def _run(command: list[str], archive: str) -> str:
    return subprocess.run([*command, archive], check=True, capture_output=True, text=True).stdout


def parse_nm(output: str, member: str) -> dict[str, set[str]]:
    """Returns member -> its forbidden undefined symbols and thread-creating functions."""
    found: dict[str, set[str]] = defaultdict(set)
    for line in output.splitlines():
        undefined = _NM_UNDEFINED.match(line)
        if undefined:
            symbol = undefined.group("symbol").strip()
            if forbidden_rules(symbol):
                found[member].add(symbol)
            continue
        defined = _NM_DEFINED_FUNCTION.match(line)
        if defined:
            symbol = defined.group("symbol").strip()
            if forbidden_rules(symbol) & THREAD_CREATION:
                found[member].add(symbol)
            continue
        header = _NM_MEMBER.match(line)
        if header:
            member = header.group("member")
    return found


def parse_nm_defined_addresses(output: str, member: str) -> dict[str, dict[int, str]]:
    """Returns member -> address -> defined non-temp function name from `nm -C` output."""
    defined_at: dict[str, dict[int, str]] = defaultdict(dict)
    for line in output.splitlines():
        defined = _NM_DEFINED_FUNCTION.match(line)
        if defined:
            symbol = defined.group("symbol").strip()
            if not _MACH_O_TEMP_LABEL.match(symbol):
                defined_at[member][int(defined.group("addr"), 16)] = symbol
            continue
        header = _NM_MEMBER.match(line)
        if header:
            member = header.group("member")
    return defined_at


def forbidden_symbols(nm: list[str], archive: str) -> dict[str, set[str]]:
    """Returns member -> the symbols of that object that parse_nm collects."""
    return parse_nm(_run(nm, archive), Path(archive).name)


def parse_objdump(
    output: str,
    member: str,
    defined_at: dict[str, dict[int, str]] | None = None,
) -> dict[str, dict[str, set[str]]]:
    """Returns member -> function -> the symbols its code relocations reference."""
    function = None
    found: dict[str, dict[str, set[str]]] = defaultdict(lambda: defaultdict(set))
    for line in output.splitlines():
        relocation = _OD_RELOCATION.match(line)
        if relocation and function is not None:
            found[member][function].add(relocation.group("symbol").strip())
            continue
        header = _OD_MEMBER.match(line)
        if header:
            member = header.group("member")
            function = None
            continue
        label = _OD_FUNCTION.match(line)
        if label:
            function = label.group("function")
            if defined_at and _MACH_O_TEMP_LABEL.match(function):
                function = defined_at.get(member, {}).get(int(label.group("addr"), 16), function)
    return found


def _mangled_to_demangled_from_nm(mangled_output: str, demangled_output: str) -> dict[str, str]:
    """Pairs mangled and demangled `nm` symbol lines from the same archive."""
    mapping: dict[str, str] = {}
    for raw_line, demangled_line in zip(
            mangled_output.splitlines(), demangled_output.splitlines(), strict=True):
        raw_match = _NM_UNDEFINED.match(raw_line) or _NM_DEFINED_FUNCTION.match(raw_line)
        dem_match = _NM_UNDEFINED.match(demangled_line) or _NM_DEFINED_FUNCTION.match(
            demangled_line)
        if not (raw_match and dem_match):
            continue
        raw_sym = raw_match.group("symbol").strip()
        dem_sym = dem_match.group("symbol").strip()
        if dem_sym == raw_sym:
            continue
        mapping[raw_sym] = dem_sym
        if raw_sym.startswith("__Z"):
            mapping[raw_sym[1:]] = dem_sym
    return mapping


def _demangle_mangled_relocations(
    functions: dict[str, dict[str, set[str]]],
    cxxfilt: str | None,
    nm_mapping: dict[str, str] | None = None,
) -> dict[str, dict[str, set[str]]]:
    """Demangles Itanium C++ relocation targets that `llvm-objdump -C` leaves mangled."""
    mapping = dict(nm_mapping or {})
    mangled = sorted({
        symbol
        for member_funcs in functions.values()
        for symbols in member_funcs.values()
        for symbol in symbols
        if symbol.startswith(("_Z", "__Z")) and symbol not in mapping
    })
    if mangled and cxxfilt:
        # Strip Mach-O's extra leading underscore so both `c++filt` and `llvm-cxxfilt` demangle `__Z`.
        normalized = [symbol[1:] if symbol.startswith("__Z") else symbol for symbol in mangled]
        demangled = subprocess.run(
            [cxxfilt],
            input="\n".join(normalized) + "\n",
            check=True,
            capture_output=True,
            text=True,
        ).stdout.splitlines()
        mapping.update(zip(mangled, demangled, strict=True))
    if not mapping:
        return functions
    return {
        member: {
            fn: {mapping.get(sym, sym) for sym in symbols}
            for fn, symbols in member_funcs.items()
        }
        for member, member_funcs in functions.items()
    }


def references(
    objdump: list[str],
    archive: str,
    defined_at: dict[str, dict[int, str]] | None = None,
    cxxfilt: str | None = None,
    nm_mapping: dict[str, str] | None = None,
) -> dict[str, dict[str, set[str]]]:
    """Returns member -> function -> the symbols its code relocations reference."""
    parsed = parse_objdump(_run(objdump, archive), Path(archive).name, defined_at)
    if cxxfilt or nm_mapping:
        return _demangle_mangled_relocations(parsed, cxxfilt, nm_mapping)
    return parsed


def _library_functions(functions: dict[str, set[str]]) -> set[str]:
    return {function for function in functions if qualified_name(function).startswith("std::")}


def _tainted(collected: set[str], functions: dict[str, set[str]],
             library: set[str]) -> dict[str, set[str]]:
    """Returns symbol -> FORBIDDEN rules for every forbidden symbol and library function."""
    tainted = {symbol: forbidden_rules(symbol) for symbol in collected}
    tainted.update({f: forbidden_rules(f) for f in functions if forbidden_rules(f)})
    changed = True
    while changed:
        changed = False
        for function in library:
            reached = [tainted[symbol] for symbol in functions[function] if symbol in tainted]
            rules = set().union(*reached) - tainted.get(function, set())
            if rules:
                tainted[function] = tainted.get(function, set()) | rules
                changed = True
    return tainted


def object_findings(collected: set[str], functions: dict[str, set[str]]) -> list[tuple]:
    """Returns (function, symbol, rules) for each forbidden reference of one object."""
    library = _library_functions(functions)
    tainted = _tainted(collected, functions, library)
    findings = []
    referenced = set()
    for function, symbols in functions.items():
        hits = symbols & tainted.keys()
        referenced |= hits
        if function not in library:
            findings += [(function, symbol, tainted[symbol]) for symbol in hits]
    unattributed = "<no function: data or unattributed reference>"
    findings += [(unattributed, symbol, tainted[symbol])
                 for symbol in sorted(collected - referenced)]
    return findings


def _is_nonempty_str_list(value: object) -> bool:
    return isinstance(value, list) and bool(value) and all(
        isinstance(item, str) and bool(item) for item in value)


def load_allowlist(path: str) -> dict:
    """Reads and validates the allow list."""
    entries = json.loads(Path(path).read_text())
    if not isinstance(entries, dict):
        raise SystemExit("allow list must be a JSON object")
    for name, entry in entries.items():
        if not isinstance(entry, dict) or set(entry) != {"reason", "functions", "rules"}:
            raise SystemExit(f"allow-list entry {name!r} needs exactly reason, functions and rules")
        if (not isinstance(entry["reason"], str) or not entry["reason"]
                or not _is_nonempty_str_list(entry["functions"])
                or not _is_nonempty_str_list(entry["rules"])):
            raise SystemExit(f"allow-list entry {name!r} has an invalid or empty field")
        unknown = set(entry["rules"]) - FORBIDDEN.keys()
        if unknown:
            raise SystemExit(f"allow-list entry {name!r} names unknown rules {sorted(unknown)}")
        creation = set(entry["rules"]) & THREAD_CREATION
        if creation:
            raise SystemExit(f"allow-list entry {name!r} allows thread creation {sorted(creation)}")
    return entries


def _allowed_by(allowlist: dict, function: str, rules: set[str]) -> str | None:
    if rules & THREAD_CREATION:
        return None
    name = qualified_name(function)
    for entry_name, entry in allowlist.items():
        if rules <= set(entry["rules"]) and name in entry["functions"]:
            return entry_name
    return None


def _nm_demangle_map(nm: list[str], archive: str, nm_output: str) -> dict[str, str]:
    """Builds a mangled-to-demangled map for `archive` using the same `nm` binary."""
    raw_nm = [arg for arg in nm if arg != "-C"]
    return _mangled_to_demangled_from_nm(_run(raw_nm, archive), nm_output)


def check(nm: list[str], objdump: list[str], allowlist: dict,
          archives: list[tuple[str, str]], cxxfilt: str | None = None) -> list[str]:
    """Returns the report lines: findings, allowed references, unused entries and a verdict."""
    findings = set()
    allowed = set()
    used = set()
    for owner, archive in sorted(archives):
        nm_output = _run(nm, archive)
        member_default = Path(archive).name
        collected = parse_nm(nm_output, member_default)
        if not collected:
            continue
        defined_at = parse_nm_defined_addresses(nm_output, member_default)
        nm_mapping = _nm_demangle_map(nm, archive, nm_output)
        functions = references(objdump, archive, defined_at, cxxfilt, nm_mapping)
        for member, symbols in sorted(collected.items()):
            for function, symbol, rules in object_findings(symbols, functions.get(member, {})):
                line = f"{owner} {member}: {function} -> {symbol} ({', '.join(sorted(rules))})"
                entry = _allowed_by(allowlist, function, rules)
                if entry is None:
                    findings.add("FORBIDDEN " + line)
                else:
                    used.add(entry)
                    allowed.add(f"ALLOWED by {entry}: {line}")
    unused = [f"UNUSED allow-list entry {name}" for name in allowlist if name not in used]
    lines = sorted(findings) + sorted(allowed) + unused
    lines.append(f"Checked {len(archives)} Donner libraries.")
    if findings or unused:
        lines.append(f"FAIL: {len(findings)} forbidden references, {len(unused)} unused "
                     "allow-list entries")
    else:
        lines.insert(0, "PASS: no forbidden threading symbol outside the allow list")
    return lines


def _resolve_tool(configured: str, fallback: str) -> str:
    """Uses the toolchain binary when populated, or falls back to PATH / /usr/bin (e.g. Xcode)."""
    if configured:
        return configured
    return shutil.which(fallback) or f"/usr/bin/{fallback}"


def _resolve_cxxfilt(nm_binary: str) -> str | None:
    """Finds a C++ demangler beside the toolchain's `nm` or on PATH, returning None if absent."""
    sibling = Path(nm_binary).with_name("llvm-cxxfilt")
    if sibling.is_file():
        return str(sibling)
    found = shutil.which("c++filt") or shutil.which("llvm-cxxfilt")
    if found:
        return found
    if Path("/usr/bin/c++filt").is_file():
        return "/usr/bin/c++filt"
    return None


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--nm", required=True)
    parser.add_argument("--objdump", required=True)
    parser.add_argument("--allowlist", required=True)
    parser.add_argument("--report", required=True)
    parser.add_argument("archives", nargs="+", help="OWNER=ARCHIVE")
    args = parser.parse_args(argv)
    archives = [tuple(value.split("=", 1)) for value in args.archives]
    nm = [_resolve_tool(args.nm, "nm"), "-C"]
    objdump = [_resolve_tool(args.objdump, "objdump"), "-d", "-r", "-C", "--no-show-raw-insn"]
    cxxfilt = _resolve_cxxfilt(nm[0])
    lines = check(nm, objdump, load_allowlist(args.allowlist), archives, cxxfilt=cxxfilt)
    Path(args.report).write_text("\n".join(lines) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
