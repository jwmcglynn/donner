#!/usr/bin/env python3
"""
Check source files for banned language patterns documented in
docs/coding_style.md "Language and Library Features".

Catches escapes like PR #415 where a `long long` template specialization
collided with a `std::int64_t` one on macOS (where int64_t IS long long)
but not on 64-bit Linux (where int64_t is long).

Rules enforced:
  - No `long long` type: use std::int64_t / std::uint64_t / std::size_t
  - No bare abort() in the browser GPU owner, editor worker and frame-driver sources: name the
    site with donner::FatalAbort
  - No `std::aligned_storage`: use alignas(T) on a byte buffer
  - No `std::aligned_union`: same reason
  - No user-defined literal operators (operator"" _foo): use named helpers
  - No `XMLQualifiedNameRef` / `RcStringOrRef` return types: return owning values instead
    These C++-specific rules apply to C++/ObjC++ source files.
  - No typographic hyphens/dashes, smart quotes, or hidden Unicode whitespace
  - No imgui / GLFW / Tracy headers outside `donner/editor/**` (path-scoped)
  - No ImGui `AddImageQuad`: present document textures through direct framebuffer composition
  - No direct TreeComponent structural mutation outside approved low-level code
  - No hand-rolled XML markup scanning in non-test C++: a find/rfind/starts_with/compare-style
    call whose argument is a markup literal ("<...", ">", "/>", "-->", "]]>", "?>", "url(#",
    '<' or '>'). Existing sites are capped per file by _XML_SCAN_ALLOWLIST.
  - No unreviewed GPU readback calls (.takeSnapshot / ->takeSnapshot / .takeSnapshotInterruptibly
    / ->takeSnapshotInterruptibly) in non-test production C++ under donner/svg/ and donner/editor/.
    Existing audited sites are capped per file by _GPU_READBACK_ALLOWLIST.
  - No new or worsened supported C++ function or method definition above the local
    decision-point complexity limit

Usage:
  python3 build_defs/check_banned_patterns.py            # Check all files
  python3 build_defs/check_banned_patterns.py FILE...    # Check specific files
"""

from __future__ import annotations

import argparse
import bisect
import os
import posixpath
import re
import subprocess
import sys
import unicodedata
from pathlib import Path
from typing import Dict, List, NamedTuple, Tuple


class _Rule(NamedTuple):
    pattern: re.Pattern
    description: str
    remediation: str
    # Path prefixes (forward-slash) where this rule does NOT apply.
    # Empty tuple means no exemptions.
    exempt_path_prefixes: Tuple[str, ...] = ()
    # Empty tuple means no path restriction; otherwise match a listed source subtree.
    applicable_path_prefixes: Tuple[str, ...] = ()


# Browser runtime code whose aborts a release WebAssembly build otherwise reports only as a bare
# "Aborted()": the browser GPU backend and editor module packages, plus the editor sources that
# run in the browser. The rest of donner/editor is shared with the native editor.
_NAMED_ABORT_PATHS = (
    "donner/editor/BrowserFileDialog.cc",
    "donner/editor/FrameCallbackAdmission.h",
    "donner/editor/WholeAppWorkerBridge.cc",
    "donner/editor/main.cc",
    "donner/editor/wasm/",
    "donner/gpu/browser/",
    "donner/svg/renderer/geode/GeodeBrowserRoot.cc",
)

_RULES: List[_Rule] = [
    _Rule(
        pattern=re.compile(r"(?<![\w.>])(?:std::)?abort\s*\(\s*\)"),
        description="bare abort in browser runtime code",
        remediation=(
            "Call donner::FatalAbort(\"<unique.site>\", {{\"name\", value}}) from "
            "donner/base/FatalAbort.h: a release WebAssembly build reports a plain abort() only "
            "as \"Aborted()\", with no site or thread."
        ),
        applicable_path_prefixes=_NAMED_ABORT_PATHS,
    ),
    _Rule(
        pattern=re.compile(r"\brequiresTextureSnapshotPresentation\s*\("),
        description="compositor depends on presentation handoff policy",
        remediation=(
            "Use supportsTextureSnapshotCompositing() for GPU payload capture and composition. "
            "Worker-to-UI transport policy does not describe same-worker GPU capability; "
            "do not select CPU readback/upload because presentation uses a different worker."
        ),
        exempt_path_prefixes=("_tests.cc",),
        applicable_path_prefixes=("donner/svg/compositor/",),
    ),
    _Rule(
        pattern=re.compile(r"\blong\s+long\b"),
        description="`long long` type",
        remediation=(
            "Use std::int64_t / std::uint64_t (width-portable) - int64_t is long long on macOS "
            "but long on Linux, causing template specialization collisions (see PR #415)."
        ),
    ),
    _Rule(
        pattern=re.compile(r"\bstd::aligned_storage\b"),
        description="std::aligned_storage",
        remediation=(
            "Use `alignas(T) std::byte buffer[N * sizeof(T)]` instead - aligned_storage is "
            "deprecated in C++23."
        ),
    ),
    _Rule(
        pattern=re.compile(r"\bstd::aligned_union\b"),
        description="std::aligned_union",
        remediation="Use `alignas` on a byte buffer instead - aligned_union is deprecated in C++23.",
    ),
    _Rule(
        pattern=re.compile(r"\boperator\s*\"\"\s*_[A-Za-z_][A-Za-z0-9_]*"),
        description="user-defined literal operator",
        remediation="Use a named helper function (e.g. `RgbHex(0xFF0000)` instead of `0xFF0000_rgb`).",
    ),
    _Rule(
        pattern=re.compile(
            r'#\s*include\s*[<"](?:imgui(?:[_/][^>"]*)?\.h|GLFW/[^>"]+|Tracy[A-Za-z]*\.h)[>"]'
        ),
        description="editor-only third-party header outside donner/editor/**",
        remediation=(
            "imgui, GLFW, and Tracy headers are only allowed under donner/editor/** "
            "(plus the //examples:svg_viewer demo binary). If you need this functionality "
            "elsewhere, expose a Donner-internal abstraction in donner/editor/ and depend "
            "on that."
        ),
        # `examples/svg_viewer` covers the canonical //examples:svg_viewer
        # demo binary that wires the editor TextEditor + AsyncSVGDocument
        # together for live demos. `examples/geode_embed` is the Geode
        # embedding reference app, whose GLFW window demonstrates how a host
        # presents Geode through its native GPU device. `examples/svg_video.cc`
        # plays its clip in such a window when built with Geode. New non-editor
        # consumers of these headers must add an explicit exemption (and a
        # justification).
        exempt_path_prefixes=(
            "donner/editor/",
            "examples/svg_viewer",
            "examples/geode_embed",
            "examples/svg_video.cc",
        ),
    ),
    _Rule(
        pattern=re.compile(
            r'#\s*include\s*[<"](?:donner/svg/components/|donner/base/xml/components/)'
        ),
        description="ECS-internal component header from outside donner/svg or donner/base",
        remediation=(
            "donner/svg/components/** and donner/base/xml/components/** are ECS-internal "
            "implementation details of the SVG pipeline. External consumers (including "
            "//donner/editor) must go through the public SVGElement / SVGGraphicsElement / "
            "SVGGeometryElement / XMLNode APIs instead. If your callsite legitimately "
            "needs a new piece of state from the ECS, add a public accessor to the "
            "SVGElement subclass rather than reaching into the component."
        ),
        # Only donner/svg and donner/base are allowed to include these
        # component headers. Notably the editor, examples, and any future
        # non-core consumer must go through the SVG public API surface.
        # The renderer bakeoff's paint resolver is a RendererInterface backend
        # like the in-tree renderers: the interface hands it gradient
        # references whose resolved geometry and stops live on these
        # components, so it reads them the same way the in-tree backends do.
        exempt_path_prefixes=(
            "donner/svg/",
            "donner/base/",
            "benchmarks/renderer_bakeoff/harness/PaintResolver.",
        ),
    ),
    _Rule(
        pattern=re.compile(r"\bAddImageQuad\s*\("),
        description="ImGui AddImageQuad texture presentation",
        remediation=(
            "Do not present document textures through ImGui quadrilateral draws. Compose document "
            "pixels through the editor's direct framebuffer path or into an explicit intermediate "
            "texture so document pixels and direct overlays share the same presentation space."
        ),
    ),
    _Rule(
        pattern=re.compile(r"\.createRenderPipeline\b|\.createComputePipeline\b"),
        description="wgpu pipeline construction outside GeodeDevice",
        remediation=(
            "wgpu-native retains every `wgpu::RenderPipeline` / `wgpu::ComputePipeline` it "
            "ever constructs internally - `wgpuDevicePoll(wait=true)` does NOT drain the "
            "pending-destroy queue for pipelines. Constructing pipelines per-frame or "
            "per-renderer leaks ~100 KB each until the driver's `maxMemoryAllocationCount` "
            "trips (Mesa lavapipe) or the process hangs (Mesa llvmpipe). See issue #575.\n"
            "    Allowed sites: GeodePipeline.cc, GeodeImagePipeline.cc, GeodeFilterEngine.cc. "
            "All pipelines must be owned by `GeodeDevice` so every renderer that shares the "
            "device reuses them. If you need a new pipeline class, add ownership to "
            "`GeodeDevice::Impl` and expose it via a `GeodeDevice` accessor - do not call "
            "`createRenderPipeline` / `createComputePipeline` from anywhere else."
        ),
        # These are the only files that legitimately call the wgpu pipeline
        # constructors - they are the pipeline *classes* themselves, owned
        # end-to-end by GeodeDevice. GeoEncoder_tests / GeodeShaders_tests
        # construct test fixtures that compile pipelines for shader-only
        # validation; they're exempt because the test binary's wgpu::Device
        # goes away at process exit, not during the test run.
        # donner/gpu/** is the Donner-owned GPU runtime:
        # `donner::gpu::Device::createRenderPipeline` / `createComputePipeline` are that
        # runtime's own validated APIs, not wgpu-native pipeline constructors, and its recording
        # backend never touches a driver. Pipeline ownership rules for that runtime are enforced
        # by its Device API and model tests.
        # GeodeWgpuAdapterDevice.cc is the Linux test-only wgpu reference: its `onCreate*Pipeline`
        # hooks are the wgpu translation of those validated APIs, and the pipelines it constructs
        # are the same GeodeDevice-owned singletons (the pipeline classes cache the handles; the
        # reference slot-owns the wgpu objects for the device's lifetime).
        exempt_path_prefixes=(
            "donner/svg/renderer/geode/GeodePipeline.cc",
            "donner/svg/renderer/geode/GeodeImagePipeline.cc",
            "donner/svg/renderer/geode/GeodeFilterEngine.cc",
            "donner/svg/renderer/geode/GeodeCheckerboardPipeline.cc",
            "donner/svg/renderer/geode/GeodeWgpuAdapterDevice.cc",
            "donner/svg/renderer/geode/tests/GeoEncoder_tests.cc",
            "donner/svg/renderer/geode/tests/GeodeShaders_tests.cc",
            "donner/gpu/",
        ),
    ),
    _Rule(
        pattern=re.compile(
            r"\.(?:insertBefore|appendChild|replaceChild|removeChild|remove)\s*\(\s*"
            r"[^;\n)]*registry"
        ),
        description="direct TreeComponent structural mutation outside TreeMutation",
        remediation=(
            "Use donner::svg::components::TreeMutation for SVG DOM tree edits so dirty flags, "
            "detached-node lifetime, collection, and mutation revisions stay coherent. "
            "TreeComponent remains only the low-level link container for XML internals, "
            "TreeMutation, and audited shadow-tree internals."
        ),
        exempt_path_prefixes=(
            "donner/base/xml/",
            "donner/svg/components/TreeMutation.cc",
            "donner/svg/components/shadow/ShadowTreeSystem.cc",
            "_tests.",
            "tests/",
        ),
    ),
]


class _BannedCharacter(NamedTuple):
    character: str
    description: str
    remediation: str


_BANNED_CHARACTERS: List[_BannedCharacter] = [
    _BannedCharacter(
        "\u00ad",
        "soft hyphen",
        "Use ASCII '-' in source text; spell intentional Unicode as an escaped code point.",
    ),
    _BannedCharacter(
        "\u2010",
        "typographic hyphen",
        "Use ASCII '-' in source text; spell intentional Unicode as an escaped code point.",
    ),
    _BannedCharacter(
        "\u2011",
        "non-breaking hyphen",
        "Use ASCII '-' in source text; spell intentional Unicode as an escaped code point.",
    ),
    _BannedCharacter(
        "\u2012",
        "figure dash",
        "Use ASCII '-' in source text; spell intentional Unicode as an escaped code point.",
    ),
    _BannedCharacter(
        "\u2013",
        "en dash",
        "Use ASCII '-' in source text; spell intentional Unicode as an escaped code point.",
    ),
    _BannedCharacter(
        "\u2014",
        "em dash",
        "Use ASCII '-' in source text; spell intentional Unicode as an escaped code point.",
    ),
    _BannedCharacter(
        "\u2015",
        "horizontal bar",
        "Use ASCII '-' in source text; spell intentional Unicode as an escaped code point.",
    ),
]

_BANNED_CHARACTERS += [
    _BannedCharacter(
        chr(codepoint),
        "smart quote",
        "Use ASCII quotes in source text; spell intentional Unicode as an escaped code point.",
    )
    for codepoint in range(0x2018, 0x2020)
]

_HIDDEN_WHITESPACE_CODEPOINTS = (
    0x00A0,  # NO-BREAK SPACE
    0x1680,  # OGHAM SPACE MARK
    0x180E,  # MONGOLIAN VOWEL SEPARATOR
    *range(0x2000, 0x2010),
    0x2028,  # LINE SEPARATOR
    0x2029,  # PARAGRAPH SEPARATOR
    0x202F,  # NARROW NO-BREAK SPACE
    0x205F,  # MEDIUM MATHEMATICAL SPACE
    0x2060,  # WORD JOINER
    0x3000,  # IDEOGRAPHIC SPACE
    0xFEFF,  # ZERO WIDTH NO-BREAK SPACE
)

_BANNED_CHARACTERS += [
    _BannedCharacter(
        chr(codepoint),
        "hidden Unicode whitespace",
        "Use ASCII space/tab/newline in source text; spell intentional Unicode as an escaped "
        "code point.",
    )
    for codepoint in _HIDDEN_WHITESPACE_CODEPOINTS
]

_BANNED_CHARACTER_BY_CHAR: Dict[str, _BannedCharacter] = {
    character.character: character for character in _BANNED_CHARACTERS
}
_BANNED_CHARACTER_RE = re.compile(
    "[" + "".join(re.escape(character) for character in _BANNED_CHARACTER_BY_CHAR) + "]"
)


# One C++ lexeme that can hide code or markup text: a comment, a raw string, or a literal.
# Whichever starts first wins, so a comment marker inside a literal is text, and so is a quote
# inside a comment. A backslash at the end of a line continues a line comment.
# A quote after an identifier character is a digit separator (1'000) unless that identifier is an
# encoding prefix (L'<').
_CPP_LEXEME_RE = re.compile(
    r"(?P<comment>//(?:\\\n|[^\n])*|/\*.*?(?:\*/|\Z))"
    r'|(?<![\w])(?:u8|u|U|L)?R"(?P<delimiter>[^()\\\s"]{0,16})\(.*?(?:\)(?P=delimiter)"|\Z)'
    r'|(?:(?<![\w])(?:u8|u|U|L))?"(?:\\.|[^"\\\n])*"?'
    r"|(?:(?<![\w])|(?<=\bu8)|(?<=\b[uUL]))'(?:\\.|[^'\\\n])*'?",
    re.DOTALL,
)
_INCLUDE_OR_CPP_LEXEME_RE = re.compile(
    r'(?P<include>#[ \t]*include[ \t]*(?:"[^"\n]*"|<[^>\n]*>))|' + _CPP_LEXEME_RE.pattern,
    re.DOTALL,
)


def _strip_comments_and_strings(text: str) -> str:
    """Remove comments and quoted literals but preserve line counts.

    `#include "..."` directives are preserved verbatim so include-path rules
    can match against the filename - otherwise the quoted include path would
    be stripped to `""` along with every other string literal.
    """

    def replace(lexeme: re.Match) -> str:
        if lexeme.group("include") is not None:
            return lexeme.group(0)
        replacement = "" if lexeme.group("comment") is not None else '""'
        return replacement + "\n" * lexeme.group(0).count("\n")

    return _INCLUDE_OR_CPP_LEXEME_RE.sub(replace, text)


_NOLINT_RE = re.compile(r"//\s*NOLINT\(banned_patterns(?::[^)]*)?\)")
_CPP_EXTS = {".cc", ".cpp", ".h", ".hpp", ".mm"}
_C_COMMENT_EXTS = _CPP_EXTS | {".js", ".ts", ".tsx", ".wgsl"}
_HASH_COMMENT_EXTS = {".bzl", ".py", ".sh"}
_SOURCE_EXTS = _CPP_EXTS | {".bzl", ".css", ".html", ".js", ".py", ".sh", ".ts", ".tsx", ".wgsl"}
_EXCLUDED_DIRECTORY_NAMES = {".git", "node_modules", "third_party"}
_EXCLUDED_DIRECTORY_PREFIXES = ("bazel-",)

_HASH_LEXEME_RE = re.compile(
    r"(?P<comment>#[^\n]*)"
    r'|"""(?:\\.|[^\\])*?"""'
    r"|'''(?:\\.|[^\\])*?'''"
    r'|"(?:\\.|[^"\\\n])*"'
    r"|'(?:\\.|[^'\\\n])*'",
    re.DOTALL,
)
_COMMENT_PLANNING_REF_RE = re.compile(
    r"(?:docs/design_docs/\d{4}|design_docs/\d{4}"
    r"|\b(?:design[- ]doc|design|doc)\s+0\d{3}\b"
    r"|(?<![.\w])0\d{3}-[a-z][a-z0-9_]*\b"
    r"|\bMilestone\s+\d+\b"
    r"|\bM\d+\.\d+\b"
    r"|\bM\d-[A-Z]\b)",
    re.IGNORECASE,
)
_COMMENT_PLANNING_EXEMPT_PATHS = (
    "build_defs/check_banned_patterns.py",
    "build_defs/check_banned_patterns_tests.py",
)
_COMMENT_PLANNING_DESCRIPTION = "design-doc or milestone reference in code comment"
_COMMENT_PLANNING_REMEDIATION = (
    "State the invariant, constraint, or measured fact directly in the comment instead of citing "
    "design-doc numbers or milestone labels."
)


def _check_comment_planning_references(
    raw: str, raw_lines: List[str], suffix: str, posix_path: str
) -> List[Tuple[int, str, str]]:
    """Flag design-doc numbers and milestone labels inside source comments."""
    if any(posix_path.endswith(path) for path in _COMMENT_PLANNING_EXEMPT_PATHS):
        return []
    if suffix in _C_COMMENT_EXTS:
        lexeme_re = _CPP_LEXEME_RE
    elif suffix in _HASH_COMMENT_EXTS:
        lexeme_re = _HASH_LEXEME_RE
    else:
        return []

    errors: List[Tuple[int, str, str]] = []
    for lexeme in lexeme_re.finditer(raw):
        comment = lexeme.group("comment")
        if comment is None:
            continue
        match = _COMMENT_PLANNING_REF_RE.search(comment)
        if match is None:
            continue
        line = raw.count("\n", 0, lexeme.start() + match.start()) + 1
        if _is_suppressed(raw_lines, line):
            continue
        errors.append(
            (
                line,
                f"{_COMMENT_PLANNING_DESCRIPTION} (`{match.group(0)}`)",
                _COMMENT_PLANNING_REMEDIATION,
            )
        )
    return errors


def _is_suppressed(raw_lines: List[str], line: int) -> bool:
    # Check the match line and up to 2 lines after for a NOLINT marker
    # (clang-format may wrap the signature onto multiple lines).
    for offset in (0, 1, 2):
        idx = line - 1 + offset
        if 0 <= idx < len(raw_lines) and _NOLINT_RE.search(raw_lines[idx]):
            return True
    return False


def _format_codepoint(character: str) -> str:
    return f"U+{ord(character):04X} {unicodedata.name(character, 'UNKNOWN')}"


def _check_banned_characters(raw: str, raw_lines: List[str]) -> List[Tuple[int, str, str]]:
    """Check raw source text for banned typographic or hidden Unicode characters."""
    errors: List[Tuple[int, str, str]] = []
    for match in _BANNED_CHARACTER_RE.finditer(raw):
        line = raw.count("\n", 0, match.start()) + 1
        if _is_suppressed(raw_lines, line):
            continue
        banned_character = _BANNED_CHARACTER_BY_CHAR[match.group(0)]
        errors.append(
            (
                line,
                f"{banned_character.description} ({_format_codepoint(banned_character.character)})",
                banned_character.remediation,
            )
        )

    return errors

_REF_RETURN_RE = re.compile(
    r"""
    ^\s*
    (?:\[\[[^\]]+\]\]\s*)*
    (?:(?:static|inline|constexpr|friend|virtual)\s+)*
    (?P<type>
      (?:const\s+)?
      (?:
        std::optional\s*<\s*
        (?:(?:[A-Za-z_][A-Za-z0-9_]*)::)*(?:XMLQualifiedNameRef|RcStringOrRef)
        \s*>
        |
        (?:(?:[A-Za-z_][A-Za-z0-9_]*)::)*(?:XMLQualifiedNameRef|RcStringOrRef)
      )
      (?:\s*[&*])?
    )
    \s+
    (?P<name>(?:(?:[A-Za-z_][A-Za-z0-9_]*)::)*[A-Za-z_][A-Za-z0-9_]*)
    \s*\((?P<params>[^;{}]*)\)
    (?P<suffix>\s*(?:const\s*)?(?:noexcept\s*)?(?:override\s*)?(?:final\s*)?(?:;|\{))
    """,
    re.MULTILINE | re.VERBOSE,
)

_REF_RETURN_EXEMPT_PATHS = (
    # RcStringOrRef is the view/owning bridge type itself. Its substring helper intentionally
    # preserves the input lifetime model.
    "donner/base/RcStringOrRef.h",
)

_MAX_METHOD_DECISION_POINTS = 10
_METHOD_DEFINITION_RE = re.compile(
    r"""
    ^[ \t]*
    (?:[A-Za-z_][A-Za-z0-9_:<>,~*&\[\] ]*[ \t]+)?
    (?P<name>(?:(?:[A-Za-z_][A-Za-z0-9_]*::)+)?~?[A-Za-z_][A-Za-z0-9_]*)
    \s*\((?P<params>[^;{}]*)\)
    \s*(?P<cv>(?:(?:const|volatile)\s*)*)(?P<ref>&&?)?\s*
    (?:noexcept(?:\s*\([^)]*\))?\s*)?(?:override\s*)?(?:final\s*)?
    \{
    """,
    re.MULTILINE | re.VERBOSE,
)
_METHOD_DECISION_RE = re.compile(
    r"\b(?:if|for|while|catch)\s*\(|\bcase\b|&&|\|\||(?<!\?)\?(?!\?)"
)
_NON_FUNCTION_DEFINITION_NAMES = {"if", "for", "while", "switch", "catch"}


def _enclosing_scopes(stripped: str, match: re.Match) -> list[tuple[int, str, str]]:
    """Return containing namespace/class scopes ordered by their source position."""
    enclosing = []
    for scope_match in _SCOPE_DEFINITION_RE.finditer(stripped, 0, match.start()):
        opening_brace = stripped.find("{", scope_match.start(), scope_match.end())
        if match.start() >= _method_body_end(stripped, opening_brace):
            continue
        class_name = scope_match.group("class")
        name = class_name or scope_match.group("namespace")
        kind = "class" if class_name else "namespace"
        # An unnamed namespace has one identity per enclosing namespace in a translation unit.
        enclosing.append((scope_match.start(), kind, name or "<anonymous>"))
    return sorted(enclosing)


def _method_definitions(stripped: str):
    """Yield methods and explicitly typed free-function definitions."""
    for match in _METHOD_DEFINITION_RE.finditer(stripped):
        name = match.group("name")
        if name in _NON_FUNCTION_DEFINITION_NAMES:
            continue
        has_return_type = bool(stripped[match.start():match.start("name")].strip())
        if "::" not in name and not has_return_type and not any(
            kind == "class" for _, kind, _ in _enclosing_scopes(stripped, match)
        ):
            continue
        yield match


def _method_body_end(stripped: str, opening_brace: int) -> int:
    """Return the matching closing brace offset, or the end of the source."""
    depth = 0
    for offset in range(opening_brace, len(stripped)):
        if stripped[offset] == "{":
            depth += 1
        elif stripped[offset] == "}":
            depth -= 1
            if depth == 0:
                return offset
    return len(stripped)


def _method_signature(match: re.Match) -> str:
    """Return a stable-enough signature key that distinguishes method overloads."""
    params = re.sub(r"\s+", " ", match.group("params").strip())
    cv_qualifiers = " ".join(match.group("cv").split())
    ref_qualifier = match.group("ref") or ""
    suffix = " ".join(part for part in (cv_qualifiers, ref_qualifier) if part)
    return f"{match.group('name')}({params})" + (f" {suffix}" if suffix else "")


_SCOPE_DEFINITION_RE = re.compile(
    r"\b(?:(?:class|struct)\s+(?P<class>[A-Za-z_][A-Za-z0-9_]*)[^;{}]*|"
    r"namespace(?:\s+(?P<namespace>[A-Za-z_][A-Za-z0-9_:]*))?\s*)\{"
)


def _qualified_method_signature(stripped: str, match: re.Match) -> str:
    """Return a signature qualified by its enclosing inline class when needed."""
    signature = _method_signature(match)
    if "::" in match.group("name"):
        return signature
    enclosing = _enclosing_scopes(stripped, match)
    if not enclosing:
        return signature
    scope = "::".join(name for _, _, name in enclosing)
    return f"{scope}::{signature}"


def _method_complexities(stripped: str) -> Dict[str, int]:
    """Return decision-point counts for supported function and method definitions."""
    result: Dict[str, int] = {}
    for match in _method_definitions(stripped):
        opening_brace = stripped.find("{", match.start(), match.end())
        body_end = _method_body_end(stripped, opening_brace)
        decision_points = len(_METHOD_DECISION_RE.findall(stripped[opening_brace:body_end]))
        signature = _qualified_method_signature(stripped, match)
        result[signature] = max(result.get(signature, 0), decision_points)
    return result


_ROLE_SUFFIXES = ("_tests", "_test", "_fuzzer", "_fuzz", "_benchmarks", "_benchmark", "_bench")
_IDENTIFIER_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")


def _strip_role_suffix(stem: str) -> Tuple[str, str]:
    """Split a known trailing file-role suffix such as `_tests` from a file stem."""
    for suffix in _ROLE_SUFFIXES:
        if stem.endswith(suffix):
            return stem[: -len(suffix)], suffix
    return stem, ""


def _renamed_identifier(old_path: str, new_path: str) -> Tuple[str, str] | None:
    """Return the (old, new) identifier implied by a file rename, such as Foo.cc -> Bar.cc.

    Matching file-role suffixes (`_tests`, `_fuzzer`, etc.) are stripped so
    `FooFilter_tests.cc` -> `BarFilter_tests.cc` implies `FooFilter` -> `BarFilter`.
    """
    old_base, old_role = _strip_role_suffix(Path(old_path).stem)
    new_base, new_role = _strip_role_suffix(Path(new_path).stem)
    if old_role != new_role or old_base == new_base:
        return None
    if not all(_IDENTIFIER_RE.fullmatch(name) for name in (old_base, new_base)):
        return None
    return old_base, new_base


def _renamed_complexities(
    complexities: Dict[str, int], renamed_identifier: Tuple[str, str] | None
) -> Dict[str, int]:
    """Add baseline keys with a renamed file's class name replaced by its new name."""
    if renamed_identifier is None:
        return complexities
    old_name, new_name = renamed_identifier
    old_name_re = re.compile(rf"\b{re.escape(old_name)}(?=$|[^A-Za-z0-9_]|Tests?\b)")
    result = dict(complexities)
    for signature, decision_points in complexities.items():
        renamed = old_name_re.sub(new_name, signature)
        result[renamed] = max(result.get(renamed, 0), decision_points)
    return result


def _check_method_complexity(
    stripped: str,
    baseline_stripped: str | None = None,
    baseline_renamed_identifier: Tuple[str, str] | None = None,
) -> List[Tuple[int, str, str]]:
    """Flag supported C++ definitions with too many decision points.

    `baseline_renamed_identifier` is the (old, new) class name implied when the baseline came from
    a file this one was renamed from; baseline definitions then also match under the new name.
    """
    baseline = (
        _renamed_complexities(_method_complexities(baseline_stripped), baseline_renamed_identifier)
        if baseline_stripped is not None
        else {}
    )
    errors: List[Tuple[int, str, str]] = []
    for match in _method_definitions(stripped):
        opening_brace = stripped.find("{", match.start(), match.end())
        body_end = _method_body_end(stripped, opening_brace)
        decision_points = len(_METHOD_DECISION_RE.findall(stripped[opening_brace:body_end]))
        baseline_decision_points = baseline.get(_qualified_method_signature(stripped, match), 0)
        if decision_points <= max(_MAX_METHOD_DECISION_POINTS, baseline_decision_points):
            continue
        line = stripped.count("\n", 0, match.start("name")) + 1
        errors.append(
            (
                line,
                (
                    f"complex method ({decision_points} decision points; "
                    f"limit {_MAX_METHOD_DECISION_POINTS})"
                ),
                (
                    f"Extract focused helpers until `{match.group('name')}` has at most "
                    f"{_MAX_METHOD_DECISION_POINTS} decision points. This mirrors the external "
                    "Complex Method gate in the local lint command."
                ),
            )
        )
    return errors


def _looks_like_parameter_list(params: str) -> bool:
    """Return true if `params` looks like C++ parameter declarations, not ctor arguments."""
    params = params.strip()
    if not params:
        return True
    if any(token in params for token in ('"', "'", "(", ")")):
        return False

    # Function signatures contain parameter types. Local direct-initialization false positives
    # usually contain literals, variable names, or function calls instead.
    return bool(
        re.search(
            r"\b(?:const|std::|donner::|xml::|svg::|RcString|XMLQualifiedName|"
            r"XMLQualifiedNameRef|RcStringOrRef|string_view|size_t|int|bool|char|auto)\b|[&*]",
            params,
        )
    )


def _check_ref_return_types(
    stripped: str, raw_lines: List[str], posix_path: str
) -> List[Tuple[int, str, str]]:
    if any(prefix in posix_path for prefix in _REF_RETURN_EXEMPT_PATHS):
        return []

    errors: List[Tuple[int, str, str]] = []
    for m in _REF_RETURN_RE.finditer(stripped):
        if not _looks_like_parameter_list(m.group("params")):
            continue

        line = stripped.count("\n", 0, m.start()) + 1
        if _is_suppressed(raw_lines, line):
            continue

        errors.append(
            (
                line,
                f"`{m.group('type').strip()}` return type",
                (
                    "Return an owning value such as XMLQualifiedName or RcString instead. "
                    "`*Ref` types are for input parameters; returning them makes it easy to "
                    "bind a view to storage owned by a temporary."
                ),
            )
        )

    return errors


_C_LIKE_LITERAL = r"\"(?:\\.|[^\"\\\n])*\"|'(?:\\.|[^'\\\n])*'"
# A search-style call and its argument list, allowing one level of nested parentheses.
_XML_SCAN_CALL_RE = re.compile(
    r"(?<![\w])(?P<call>find|rfind|find_first_of|find_last_of|starts_with|ends_with|compare|"
    r"contains|StartsWith|EndsWith|Contains|Find)\s*\("
    r"(?P<args>(?:" + _C_LIKE_LITERAL + r"|\((?:" + _C_LIKE_LITERAL + r"|[^;()\"'])*\)|[^;()\"'])*)"
    r"\)"
)
# Tokenizes an argument list so only top-level literal arguments are examined.
_XML_SCAN_ARGUMENT_TOKEN_RE = re.compile(
    r"(?P<literal>" + _C_LIKE_LITERAL + r")|\((?:" + _C_LIKE_LITERAL + r"|[^;()\"'])*\)|.",
    re.DOTALL,
)
# A bare `<`, or `<` opening a tag, end tag, comment, CDATA section or processing instruction.
# Operator text such as "<=", "<<" or "<>" is not markup.
_XML_MARKUP_LITERAL_RE = re.compile(r"<|<[A-Za-z_:/!?].*|>|/>|-->|\]\]>|\?>|url\(#.*", re.DOTALL)
# A literal wrapped in a string constructor, `find(std::string_view("</"))`, is still the argument.
_XML_SCAN_WRAPPED_LITERAL_RE = re.compile(
    r"(?<![\w:])(?:std::)?(?:string_view|string|RcString)\s*\(\s*(?P<literal>"
    + _C_LIKE_LITERAL
    + r")\s*\)"
)
_XML_SCAN_DESCRIPTION = "hand-rolled XML markup scan"
_XML_SCAN_REMEDIATION = (
    "Derive markup boundaries from the parse or token stream you already have: XMLNode location "
    "accessors, attribute source locations, XMLParser::GetAttributeLocation, or xml::Tokenize for "
    "tolerant cursor, highlight, and source-bounds work. A named exception carries "
    "`// NOLINT(banned_patterns: xml-scan <exception>)`; see AGENTS.md."
)
# Exception names accepted by the xml-scan suppression marker (see AGENTS.md).
_XML_SCAN_EXCEPTIONS = (
    "xml-parser",
    "xml-tokenizer",
    "dirty-range-fallback",
    "syntax-highlight",
    "css-tokenizer",
    "test-literal",
)
_XML_SCAN_SUPPRESSION_RE = re.compile(
    r"//\s*NOLINT\(banned_patterns:\s*xml-scan\s+(?P<exception>[a-z-]+)\b[^)]*\)"
)
# The strict parser, the error-recovery tokenizer and the CSS tokenizer are the scanners.
_XML_SCAN_EXEMPT_PATHS = (
    "donner/base/xml/XMLParser.cc",
    "donner/base/xml/XMLTokenizer.h",
    "donner/css/parser/details/Tokenizer.cc",
)
_XML_SCAN_TEST_PATH_RE = re.compile(
    r"(?:^|/)(?:tests?|testing)/|_tests?\.[a-z]+$|_fuzzer\.[a-z]+$"
)
# Preexisting sites, capped per file. The cap must equal the file's current count: growth fails, and
# so does a stale cap after a site is removed, so the list only ratchets down.
_XML_SCAN_ALLOWLIST: Dict[str, int] = {
    "donner/base/xml/XMLDocument.cc": 1,
    "donner/benchmarks/StructuredEditingPerfBench.cpp": 1,
    "donner/editor/DocumentSyncController.cc": 2,
    "donner/editor/FocusView.cc": 2,
    "donner/editor/FontPreviewCache.cc": 3,
    "donner/editor/SidebarPresenter.cc": 1,
    "donner/editor/XmlAutocomplete.cc": 1,
    "tools/svg_suite/Provenance.cc": 3,
}


def _strip_comments_keep_literals(text: str) -> Tuple[str, List[Tuple[int, int]]]:
    """Blank out C++ comments with spaces, keeping literals, offsets and line numbers intact.

    Returns the text and the [start, end) offsets of its string and character literals.
    """
    literals: List[Tuple[int, int]] = []

    def replace(lexeme: re.Match) -> str:
        if lexeme.group("comment") is not None:
            return re.sub(r"[^\n]", " ", lexeme.group(0))
        literals.append(lexeme.span())
        return lexeme.group(0)

    return _CPP_LEXEME_RE.sub(replace, text), literals


def _xml_scan_suppressed(raw_lines: List[str], line: int) -> bool:
    markers = (
        _XML_SCAN_SUPPRESSION_RE.search(raw_lines[idx])
        for idx in range(line - 1, min(line + 2, len(raw_lines)))
    )
    return any(marker and marker.group("exception") in _XML_SCAN_EXCEPTIONS for marker in markers)


def _markup_scan_lines(text: str, literal_spans: List[Tuple[int, int]]) -> List[int]:
    """Return the line of every search call outside a literal whose top-level argument is markup."""
    literal_starts = [start for start, _ in literal_spans]
    lines: List[int] = []
    position = 0
    while call := _XML_SCAN_CALL_RE.search(text, position):
        # Resume just past the call name so a nested call in its arguments is also examined.
        position = call.start("call") + 1
        enclosing = bisect.bisect_right(literal_starts, call.start()) - 1
        inside_literal = enclosing >= 0 and call.start() < literal_spans[enclosing][1]
        literals = (
            token.group("literal")[1:-1]
            for token in _XML_SCAN_ARGUMENT_TOKEN_RE.finditer(
                _XML_SCAN_WRAPPED_LITERAL_RE.sub(r"\g<literal>", call.group("args"))
            )
            if token.group("literal")
        )
        if not inside_literal and any(_XML_MARKUP_LITERAL_RE.fullmatch(arg) for arg in literals):
            lines.append(text.count("\n", 0, call.start()) + 1)
    return lines


def _check_xml_scanning(
    raw: str, raw_lines: List[str], posix_path: str
) -> List[Tuple[int, str, str]]:
    """Flag search calls over raw markup in non-test C++, beyond the file's allowlisted count."""
    exempt_paths = (posix_path.endswith(path) for path in _XML_SCAN_EXEMPT_PATHS)
    if _XML_SCAN_TEST_PATH_RE.search(posix_path) or any(exempt_paths):
        return []

    hits = [
        line
        for line in _markup_scan_lines(*_strip_comments_keep_literals(raw))
        if not _xml_scan_suppressed(raw_lines, line)
    ]
    allowed = next(
        (count for path, count in _XML_SCAN_ALLOWLIST.items() if posix_path.endswith(path)), 0
    )
    if len(hits) < allowed:
        return [_stale_xml_scan_cap(len(hits), allowed)]
    if len(hits) == allowed:
        return []
    detail = f" ({len(hits)} sites, allowlist cap {allowed})" if allowed else ""
    return [(line, _XML_SCAN_DESCRIPTION + detail, _XML_SCAN_REMEDIATION) for line in hits]


def _stale_xml_scan_cap(hits: int, allowed: int) -> Tuple[int, str, str]:
    action = (
        "remove this file's entry" if hits == 0 else f"lower this file's cap to {hits}"
    )
    return (
        1,
        f"stale {_XML_SCAN_DESCRIPTION} allowlist cap ({hits} sites, allowlist cap {allowed})",
        f"A grandfathered site was removed: {action} in _XML_SCAN_ALLOWLIST in "
        "build_defs/check_banned_patterns.py so the cap cannot be reused.",
    )


def _names_existing_file(root: Path, path: str) -> bool:
    """Return true if `path` names a file under `root`, with every component spelled as on disk."""
    directory = root
    for component in path.split("/"):
        if not directory.is_dir() or component not in os.listdir(directory):
            return False
        directory = directory / component
    return directory.is_file()


def _listed_path_problem(root: Path, path: str) -> str | None:
    if "\\" in path or path.startswith("/") or path != posixpath.normpath(path):
        return "is not a normalized repository-relative path; write it as `dir/File.cc`"
    if not _names_existing_file(root, path):
        return "does not exist; remove the entry or move it to the new path"
    return None


def _invalid_xml_scan_list_entries(root: Path) -> List[str]:
    """Describe allowlist and exemption entries that cannot match a file under `root`."""
    problems = [
        f"{path}: _XML_SCAN_ALLOWLIST cap {cap}; remove the entry, a cap must be positive"
        for path, cap in _XML_SCAN_ALLOWLIST.items()
        if cap <= 0
    ]
    for name, paths in (
        ("_XML_SCAN_ALLOWLIST", _XML_SCAN_ALLOWLIST),
        ("_XML_SCAN_EXEMPT_PATHS", _XML_SCAN_EXEMPT_PATHS),
    ):
        problems.extend(
            f"{path}: listed in {name} but {problem}"
            for path in paths
            if (problem := _listed_path_problem(root, path))
        )
    return problems


_GPU_READBACK_SCOPE_RE = re.compile(r"(?:^|/)(?:donner/svg|donner/editor)/")
_GPU_READBACK_EXCLUDED_PATH_RE = re.compile(
    r"(?:^|/)(?:tests|fuzz|repro|benchmarks|tool)/|_tests?\.[a-z]+$"
)
_GPU_READBACK_CALL_RE = re.compile(r"(?:\.|->)\s*takeSnapshot(?:Interruptibly)?\s*\(")
_GPU_READBACK_DESCRIPTION = "unreviewed GPU readback call"
_GPU_READBACK_REMEDIATION = (
    "Keep ordinary rendering, retained tiles, composition, and presentation GPU resident using "
    "takeTextureSnapshot() instead of takeSnapshot()/takeSnapshotInterruptibly(). If a bounded "
    "CPU consumer explicitly requires pixel readback, add or update its audited entry and cap in "
    "_GPU_READBACK_ALLOWLIST in build_defs/check_banned_patterns.py with a concise justification."
)
# Audited production readback sites, capped per file. The cap must equal the file's current count:
# growth fails, and a stale cap after a site is removed fails so the list only ratchets down.
_GPU_READBACK_ALLOWLIST: Dict[str, int] = {
    # Overlay chrome rasterization via CreateSerialRenderer() before GL texture upload.
    "donner/editor/DocumentPresentationCompositor.cc": 1,
    # Non-texture-compositing icon raster fallback and explicit atlas CPU bitmap materialization.
    "donner/editor/EmbeddedSvgIcon.cc": 3,
    # Explicit interruptible CPU thumbnail capture (including test readback) and planned snapshot.
    "donner/editor/RenderWorker.cc": 3,
    # One-shot rotate cursor rasterization into straight-alpha RGBA cursor bytes.
    "donner/editor/RotateCursorSet.cc": 1,
    # Synchronous RenderSession snapshot into its CPU output bitmap.
    "donner/editor/app/EditorApp.cc": 1,
    # Diagnostic pixel-identity verification snapshot capture.
    "donner/svg/compositor/CompositorController.cc": 1,
    # Lazy CompositorLayer::bitmap() readback accessor for explicit CPU consumers.
    "donner/svg/compositor/CompositorLayer.h": 1,
    # Non-texture-compositing backend fallback for OpenType SVG glyph images.
    "donner/svg/renderer/OpenTypeSvgGlyphRenderer.cc": 1,
    # Thumbnail/atlas non-texture fallbacks and Renderer::takeSnapshot[Interruptibly] forwarding.
    "donner/svg/renderer/Renderer.cc": 4,
    # RendererDriver::takeSnapshot() forwarding and non-texture filter-raster fallback.
    "donner/svg/renderer/RendererDriver.cc": 2,
    # Lazy RendererImage::bitmap() readback accessor for explicit CPU consumers.
    "donner/svg/renderer/RendererImage.h": 1,
    # Explicit C-ABI RGBA pixel buffer export for JS callers (donner_render_svg).
    "donner/svg/renderer/wasm/wasm_bridge.cc": 1,
    # Explicit C-ABI Geode RGBA pixel buffer export for JS callers.
    "donner/svg/renderer/wasm/wasm_bridge_geode.cc": 1,
}


def _check_gpu_readbacks(stripped: str, posix_path: str) -> List[Tuple[int, str, str]]:
    """Flag unreviewed takeSnapshot[Interruptibly] member calls beyond a file's allowlist cap."""
    scope = _GPU_READBACK_SCOPE_RE.search(posix_path)
    if scope is None or _GPU_READBACK_EXCLUDED_PATH_RE.search(posix_path[scope.start():]):
        return []

    hits = [
        stripped.count("\n", 0, match.start()) + 1
        for match in _GPU_READBACK_CALL_RE.finditer(stripped)
    ]
    relative_path = posix_path[scope.start():].lstrip("/")
    allowed = _GPU_READBACK_ALLOWLIST.get(relative_path, 0)
    if len(hits) < allowed:
        return [_stale_gpu_readback_cap(len(hits), allowed)]
    if len(hits) == allowed:
        return []
    detail = f" ({len(hits)} sites, allowlist cap {allowed})" if allowed else ""
    return [(line, _GPU_READBACK_DESCRIPTION + detail, _GPU_READBACK_REMEDIATION) for line in hits]


def _stale_gpu_readback_cap(hits: int, allowed: int) -> Tuple[int, str, str]:
    action = "remove this file's entry" if hits == 0 else f"lower this file's cap to {hits}"
    return (
        1,
        f"stale {_GPU_READBACK_DESCRIPTION} allowlist cap ({hits} sites, allowlist cap {allowed})",
        f"An audited readback site was removed: {action} in _GPU_READBACK_ALLOWLIST in "
        "build_defs/check_banned_patterns.py so the cap cannot be reused.",
    )


def _invalid_gpu_readback_list_entries(root: Path) -> List[str]:
    """Describe GPU readback allowlist entries that cannot match a file under `root`."""
    problems = [
        f"{path}: _GPU_READBACK_ALLOWLIST cap {cap}; remove the entry, a cap must be positive"
        for path, cap in _GPU_READBACK_ALLOWLIST.items()
        if cap <= 0
    ]
    problems.extend(
        f"{path}: listed in _GPU_READBACK_ALLOWLIST but {problem}"
        for path in _GPU_READBACK_ALLOWLIST
        if (problem := _listed_path_problem(root, path))
    )
    return problems


def _report_invalid_allowlist_entries() -> int:
    root = Path.cwd()
    problems = _invalid_xml_scan_list_entries(root) + _invalid_gpu_readback_list_entries(root)
    for problem in problems:
        print(problem)
    if problems:
        print("    Fix the entry in build_defs/check_banned_patterns.py so no cap or exemption is")
        print("    left for a path that no file occupies.")
    return len(problems)


def _rule_applies_to_path(rule: _Rule, posix_path: str) -> bool:
    applies = not rule.applicable_path_prefixes or any(
        prefix in posix_path for prefix in rule.applicable_path_prefixes
    )
    exempt = any(prefix in posix_path for prefix in rule.exempt_path_prefixes)
    return applies and not exempt


def check_file(
    path: Path,
    *,
    check_method_complexity: bool = False,
    method_complexity_baseline: str | None = None,
    method_complexity_baseline_renamed_identifier: Tuple[str, str] | None = None,
) -> List[Tuple[int, str, str]]:
    """Check a single file; return list of (line_number, description, remediation).

    Lines marked `// NOLINT(banned_patterns)` or `// NOLINT(banned_patterns: reason)`
    are exempted.
    """
    try:
        raw = path.read_text(encoding="utf-8")
    except (UnicodeDecodeError, IOError):
        return []

    raw_lines = raw.splitlines()
    posix_path = path.as_posix()
    errors = _check_banned_characters(raw, raw_lines)
    errors.extend(_check_comment_planning_references(raw, raw_lines, path.suffix, posix_path))
    if path.suffix not in _CPP_EXTS:
        return sorted(errors)

    stripped = _strip_comments_and_strings(raw)

    for rule in _RULES:
        if not _rule_applies_to_path(rule, posix_path):
            continue
        for m in rule.pattern.finditer(stripped):
            line = stripped.count("\n", 0, m.start()) + 1
            if _is_suppressed(raw_lines, line):
                continue
            errors.append((line, rule.description, rule.remediation))

    errors.extend(_check_ref_return_types(stripped, raw_lines, posix_path))
    errors.extend(_check_xml_scanning(raw, raw_lines, posix_path))
    errors.extend(_check_gpu_readbacks(stripped, posix_path))
    if check_method_complexity:
        errors.extend(
            _check_method_complexity(
                stripped,
                method_complexity_baseline,
                method_complexity_baseline_renamed_identifier,
            )
        )

    return sorted(errors)


def _iter_source_files(paths: List[Path]) -> List[Path]:
    result: List[Path] = []
    for p in paths:
        if p.is_file():
            if p.suffix in _SOURCE_EXTS:
                result.append(p)
        elif p.is_dir():
            if p.name in _EXCLUDED_DIRECTORY_NAMES or p.name.startswith(
                _EXCLUDED_DIRECTORY_PREFIXES
            ):
                continue

            for root, directory_names, file_names in os.walk(p):
                directory_names[:] = [
                    name
                    for name in directory_names
                    if name not in _EXCLUDED_DIRECTORY_NAMES
                    and not name.startswith(_EXCLUDED_DIRECTORY_PREFIXES)
                ]
                root_path = Path(root)
                result.extend(
                    root_path / name
                    for name in file_names
                    if Path(name).suffix in _SOURCE_EXTS
                )
    return sorted(result)


def main(argv: List[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument(
        "paths",
        nargs="*",
        help="Files or directories to check (default: donner/ and examples/)",
    )
    parser.add_argument(
        "--check-method-complexity",
        action="store_true",
        help="Apply the local Complex Method decision-point limit to the selected C++ files.",
    )
    parser.add_argument(
        "--complexity-baseline-ref",
        help=(
            "Git ref used to suppress definitions that already exceeded the complexity limit. "
            "A file renamed since the ref is compared with its baseline path, and a class "
            "renamed with the file matches under its new name. Requires --check-method-complexity."
        ),
    )
    parser.add_argument(
        "--require-allowlisted-files",
        action="store_true",
        help=(
            "Fail when an XML markup scan or GPU readback allowlist or exemption entry is "
            "malformed or names no file under the working directory."
        ),
    )
    parser.add_argument("--allowlist-only", action="store_true", help="Check that exempted paths still exist.")
    args = parser.parse_args(argv[1:])

    if args.allowlist_only:
        return int(bool(_report_invalid_allowlist_entries()))
    return _check_requested_paths(args)


def _resolve_baseline_commit(baseline_ref: str) -> str | None:
    """Resolve `baseline_ref` to a commit SHA, rejecting option-like or unknown refs."""
    completed = subprocess.run(
        ["git", "rev-parse", "--verify", "--end-of-options", f"{baseline_ref}^{{commit}}"],
        check=False,
        capture_output=True,
        text=True,
    )
    if completed.returncode != 0:
        return None
    return completed.stdout.strip()


def _renamed_sources(baseline_commit: str) -> Dict[str, str]:
    """Map each C++ file renamed since `baseline_commit` in the working tree to its old path."""
    completed = subprocess.run(
        [
            "git",
            "diff",
            "-M",
            "-l0",
            "-z",
            "--name-status",
            "--diff-filter=R",
            "--end-of-options",
            baseline_commit,
            "--",
        ]
        + [f"*{extension}" for extension in sorted(_CPP_EXTS)],
        check=False,
        capture_output=True,
        text=True,
    )
    if completed.returncode != 0:
        return {}
    fields = completed.stdout.split("\0")
    # Each rename is a status (R<similarity>), the old path, and the new path.
    return {
        fields[index + 2]: fields[index + 1]
        for index in range(0, len(fields) - 2, 3)
        if fields[index].startswith("R")
    }


def _complexity_baseline(
    baseline_commit: str | None, file_path: Path, renames: Dict[str, str]
) -> Tuple[str | None, Tuple[str, str] | None]:
    """Return the stripped baseline source and any class rename implied by a file rename."""
    if baseline_commit is None or file_path.suffix not in _CPP_EXTS:
        return None, None
    relative_path = Path(os.path.relpath(file_path, Path.cwd())).as_posix()
    if relative_path not in renames and relative_path in renames.values():
        return None, None
    baseline_path = renames.get(relative_path, relative_path)
    completed = subprocess.run(
        ["git", "show", f"{baseline_commit}:{baseline_path}"],
        check=False,
        capture_output=True,
        text=True,
    )
    if completed.returncode != 0:
        return None, None
    renamed_identifier = (
        _renamed_identifier(baseline_path, relative_path)
        if baseline_path != relative_path
        else None
    )
    return _strip_comments_and_strings(completed.stdout), renamed_identifier


def _prepare_complexity_baseline(args) -> Tuple[str | None, Dict[str, str], bool]:
    """Resolve the baseline commit and rename map when method-complexity baselining is active."""
    if not (args.check_method_complexity and args.complexity_baseline_ref):
        return None, {}, True
    baseline_commit = _resolve_baseline_commit(args.complexity_baseline_ref)
    if baseline_commit is None:
        print(
            f"ERROR: invalid --complexity-baseline-ref: {args.complexity_baseline_ref}",
            file=sys.stderr,
        )
        return None, {}, False
    return baseline_commit, _renamed_sources(baseline_commit), True


def _check_requested_paths(args) -> int:
    inputs = [Path(p) for p in args.paths] if args.paths else [Path("donner"), Path("examples")]
    files = _iter_source_files(inputs)
    if not files:
        print("No source files found to check.", file=sys.stderr)
        return 0

    total_errors = _report_invalid_allowlist_entries() if args.require_allowlisted_files else 0
    baseline_commit, renames, baseline_ok = _prepare_complexity_baseline(args)
    if not baseline_ok:
        return 1
    for f in files:
        baseline, renamed_identifier = _complexity_baseline(baseline_commit, f, renames)
        errors = check_file(
            f,
            check_method_complexity=args.check_method_complexity,
            method_complexity_baseline=baseline,
            method_complexity_baseline_renamed_identifier=renamed_identifier,
        )
        for line, desc, remediation in errors:
            total_errors += 1
            print(f"{f}:{line}: {desc}")
            print(f"    {remediation}")

    if total_errors:
        print(
            f"\n{total_errors} banned pattern(s) found. See docs/coding_style.md "
            f"'Language and Library Features' for details.",
            file=sys.stderr,
        )
        return 1

    print(f"OK: {len(files)} file(s) checked, no banned patterns found.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
