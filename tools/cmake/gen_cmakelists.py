#!/usr/bin/env python3
"""
Generate CMakeLists.txt files for Donner libraries using Bazel query.

This script performs three high-level steps:

1.  **generate_root()**
    Creates the project-level `CMakeLists.txt`, declares external
    dependencies via FetchContent (absl, EnTT, googletest, …),
    embeds Skia, and wires up umbrella and convenience libraries.

2.  **generate_all_packages()**
    Mirrors the public `//:donner` dependency closure (`cc_library`,
    `cc_binary`, and `embed_resources`) as CMake targets with appropriate
    source files, include paths, and transitive dependencies. `cc_test`
    targets are not part of the mirror: tests depend on the public
    libraries rather than the reverse, so no test-only leaf can enter the
    queried closure (issue #1212). Run unit tests with Bazel instead.

The generated tree lets consumers build Donner without Bazel, while
retaining the original dependency graph.
"""

from __future__ import annotations

import argparse
import itertools
from contextlib import ExitStack, contextmanager
import ast
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import (
    Any,
    DefaultDict,
    Dict,
    FrozenSet,
    Iterable,
    List,
    Optional,
    Set,
    Tuple,
)

# The emitted CMakeLists.txt files are git-ignored, so the repository-wide
# no-Rust scan never sees them. This generator is where they do exist, and
# `--check` is the gate that reads them, using the same token list.
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "rust_boundary"))

from rust_scopes import CMAKE_RUST_TOKENS  # noqa: E402  (path set just above)

#
# Bazel helpers
#

# Use bzlmod-aware queries since this repository relies on MODULE.bazel.
BAZEL_PREFIX = ["bazel"]


def _set_bazel_startup_args(startup_args: Iterable[str]) -> None:
    """Configure Bazel startup arguments used by generator queries."""
    global BAZEL_PREFIX
    BAZEL_PREFIX = ["bazel", *startup_args]

# When running in --check mode, warn about unmapped deps instead of silently dropping them.
_unmapped_deps: List[str] = []

#
# Global state collected while emitting libraries
#

_EXTERNAL_DEPS_MANIFEST = Path(__file__).with_name("external_deps.json")


@dataclass(frozen=True)
class CMakeConfig:
    """One Bazel configuration sampled by the CMake generator."""

    name: str
    bazel_args: Tuple[str, ...]
    text: bool
    text_full: bool
    filters: bool
    threading: bool = True


_FEATURE_CONFIGS: Tuple[CMakeConfig, ...] = (
    CMakeConfig("default", (), text=True, text_full=False, filters=True),
    CMakeConfig("no_text", ("--config=no-text",), text=False, text_full=False, filters=True),
    CMakeConfig("no_filters", ("--config=no-filters",), text=True, text_full=False, filters=False),
    CMakeConfig("tiny", ("--config=tiny",), text=False, text_full=False, filters=False),
    CMakeConfig("text_full", ("--config=text-full",), text=True, text_full=True, filters=True),
    CMakeConfig(
        "text_full_no_filters",
        ("--config=text-full", "--config=no-filters"),
        text=True,
        text_full=True,
        filters=False,
    ),
)

# The matrix covers every valid combination of the public CMake feature
# booleans (`DONNER_TEXT_FULL` implies `DONNER_TEXT`), each with threading on
# and off.  Per-config Bazel attrs are merged into CMake conditions from this
# truth table.
CMAKE_CONFIGS: Tuple[CMakeConfig, ...] = _FEATURE_CONFIGS + tuple(
    CMakeConfig(
        config.name + "_no_threads",
        config.bazel_args + ("--//donner/base:threading=false",),
        text=config.text,
        text_full=config.text_full,
        filters=config.filters,
        threading=False,
    )
    for config in _FEATURE_CONFIGS
)

_CONFIG_BY_NAME = {config.name: config for config in CMAKE_CONFIGS}
_ALL_CONFIG_NAMES: FrozenSet[str] = frozenset(_CONFIG_BY_NAME)


@dataclass(frozen=True)
class ExternalDepResolution:
    """How a Bazel external label is represented in generated CMake."""

    kind: str
    value: Optional[str] = None
    include_dirs: Optional[str] = None


@dataclass(frozen=True)
class ExternalDepManifest:
    """Parsed external dependency manifest."""

    targets: Dict[str, str]
    system: Dict[str, Tuple[str, str]]
    ignored: Set[str]
    ignored_prefixes: Tuple[Tuple[str, Tuple[str, ...]], ...]


_external_dep_manifest_cache: Optional[ExternalDepManifest] = None


def _load_external_dep_manifest() -> ExternalDepManifest:
    """Load the declarative Bazel-label → CMake external dependency manifest."""
    global _external_dep_manifest_cache
    if _external_dep_manifest_cache is not None:
        return _external_dep_manifest_cache

    data = json.loads(_EXTERNAL_DEPS_MANIFEST.read_text())
    targets: Dict[str, str] = {}
    system: Dict[str, Tuple[str, str]] = {}
    ignored: Set[str] = set()
    ignored_prefixes: List[Tuple[str, Tuple[str, ...]]] = []

    for entry in data.get("targets", []):
        cmake_target = entry["cmake"]
        for label in entry.get("labels", []):
            targets[label] = cmake_target

    for entry in data.get("system", []):
        libraries = entry["libraries"]
        include_dirs = entry["include_dirs"]
        for label in entry.get("labels", []):
            system[label] = (libraries, include_dirs)

    for entry in data.get("ignore", []):
        ignored.update(entry.get("labels", []))

    for entry in data.get("ignore_prefixes", []):
        except_labels = tuple(entry.get("except_labels", []))
        for prefix in entry.get("prefixes", []):
            ignored_prefixes.append((prefix, except_labels))

    _external_dep_manifest_cache = ExternalDepManifest(
        targets=targets,
        system=system,
        ignored=ignored,
        ignored_prefixes=tuple(ignored_prefixes),
    )
    return _external_dep_manifest_cache


def _resolve_external_dep(dep: str) -> Optional[ExternalDepResolution]:
    """Resolve an external Bazel dep using tools/cmake/external_deps.json."""
    manifest = _load_external_dep_manifest()
    if dep in manifest.targets:
        return ExternalDepResolution("target", manifest.targets[dep])
    if dep in manifest.system:
        libraries, include_dirs = manifest.system[dep]
        return ExternalDepResolution("system", libraries, include_dirs)
    if dep in manifest.ignored:
        return ExternalDepResolution("ignore")

    for prefix, except_labels in manifest.ignored_prefixes:
        if dep.startswith(prefix) and dep not in except_labels:
            return ExternalDepResolution("ignore")

    return None

# Helper constants for CMake condition strings.
_TINY_SKIA = 'DONNER_RENDERER_BACKEND STREQUAL "tiny_skia"'
_TEXT_FULL = "DONNER_TEXT_FULL"

#
# MODULE.bazel version extraction
#


def _find_module_bazel() -> Path:
    """Locate MODULE.bazel relative to the script or working directory."""
    # Try working directory first, then script directory
    for base in [Path.cwd(), Path(__file__).resolve().parent.parent.parent]:
        p = base / "MODULE.bazel"
        if p.exists():
            return p
    raise FileNotFoundError("Cannot find MODULE.bazel")


def _parse_git_repositories(content: str, versions: Dict[str, str]) -> None:
    """Mutate `versions` by scanning `content` for git_repository /
    new_git_repository blocks. Used for both MODULE.bazel and the
    third_party/bazel/non_bcr_deps.bzl module extension (which hides
    non-BCR deps behind dev_dependency).
    """
    for m in re.finditer(r'(?:new_)?git_repository\(([^)]+)\)', content):
        block = m.group(1)
        name_m = re.search(r'name\s*=\s*"([^"]+)"', block)
        if not name_m:
            continue
        name = name_m.group(1)
        tag_m = re.search(r'tag\s*=\s*"([^"]+)"', block)
        commit_m = re.search(r'commit\s*=\s*"([^"]+)"', block)
        if tag_m:
            versions[name] = tag_m.group(1)
        elif commit_m:
            versions[name] = commit_m.group(1)


def extract_versions_from_module_bazel() -> Dict[str, str]:
    """Parse MODULE.bazel to extract canonical dependency versions/commits.

    Returns a dict mapping dependency name to version string or git commit/tag.
    This is used to keep FetchContent declarations in sync with Bazel.

    Also parses third_party/bazel/non_bcr_deps.bzl (the dev-only module
    extension that hides Skia/HarfBuzz/WOFF2/Dawn/etc. from BCR consumers)
    so that gen_cmakelists.py can still discover the version pins for those
    deps when emitting FetchContent declarations for CMake users.
    """
    module_path = _find_module_bazel()
    content = module_path.read_text()

    versions: Dict[str, str] = {}

    # Match bazel_dep(name = "...", version = "...")
    for m in re.finditer(
        r'bazel_dep\(\s*name\s*=\s*"([^"]+)"\s*,\s*(?:repo_name\s*=\s*"[^"]+"\s*,\s*)?version\s*=\s*"([^"]+)"',
        content,
    ):
        versions[m.group(1)] = m.group(2)

    # git_repository / new_git_repository blocks in MODULE.bazel proper.
    _parse_git_repositories(content, versions)

    # Also scan the non_bcr_deps module extension, which is where
    # skia/harfbuzz/woff2/dawn/resvg-test-suite/bazel_clang_tidy live now
    # that they are hidden from BCR consumers.
    non_bcr_path = module_path.parent / "third_party" / "bazel" / "non_bcr_deps.bzl"
    if non_bcr_path.exists():
        _parse_git_repositories(non_bcr_path.read_text(), versions)

    return versions


# Map from MODULE.bazel dep name to
# (FetchContent name, git URL, expected normalized release, immutable commit).
_MODULE_TO_FETCHCONTENT: Dict[str, Tuple[str, str, str, str]] = {
    "googletest": (
        "googletest", "https://github.com/google/googletest.git",
        "v1.18.0", "063de7e9578f82b369302001269680b4b1553359",
    ),
    "nlohmann_json": (
        "nlohmann_json", "https://github.com/nlohmann/json.git",
        "v3.12.0", "55f93686c01528224f448c19128836e7df245f72",
    ),
    "zlib": (
        "zlib", "https://github.com/madler/zlib.git",
        "v1.3.2", "da607da739fa6047df13e66a2af6b8bec7c2a498",
    ),
    "rules_cc": (
        "rules_cc", "https://github.com/bazelbuild/rules_cc.git",
        "0.2.29", "f35587948087313d43abb236e60deb3aa396a450",
    ),
    "pixelmatch-cpp17": (
        "pixelmatch-cpp17",
        "https://github.com/jwmcglynn/pixelmatch-cpp17.git",
        "v2.0.0",
        "25b82299cbedc24b61af3f440c83f9b64cf18ce9",
    ),
}

# These don't map cleanly from MODULE.bazel and keep their hardcoded values.
# - absl: not a direct bazel_dep (pulled in transitively) so no version in MODULE.bazel
# - entt: vendored as a git subtree under third_party/entt, so there's no
#   bazel_dep/git_repository block for gen_cmakelists.py to read the version
#   from. Keep this tag in sync with the `git subtree add/pull` command when
#   bumping entt. CMake users still FetchContent entt as before; only Bazel
#   uses the vendored tree.
_HARDCODED_FETCHCONTENT = {
    "absl": (
        "absl", "https://github.com/abseil/abseil-cpp.git",
        "bc257a88f7c1939f24e0379f14a3589e926c950c",
    ),
    "entt": (
        "entt", "https://github.com/skypjack/entt.git",
        "b4e58bdd364ad72246c123a0c28538eab3252672",
    ),
}


# Bazel fetches WOFF2 as a release tag's source archive (third_party/bazel/non_bcr_deps.bzl);
# CMake clones the commit that tag names, so the patch step runs in the decoder's own checkout.
_WOFF2_RELEASE = ("v1.0.3", "4edca8e204ce91eb79a0d4064a3801c075bb971e")
_WOFF2_ARCHIVE = re.compile(
    r'http_archive\(\s*name\s*=\s*"woff2",[^)]*?'
    r'urls\s*=\s*\["https://github\.com/google/woff2/archive/refs/tags/([^"/]+)\.tar\.gz"\]',
    re.DOTALL,
)


def woff2_fetchcontent_commit(non_bcr_deps: str) -> str:
    """Return the commit CMake clones for WOFF2, failing if Bazel fetches another release."""
    match = _WOFF2_ARCHIVE.search(non_bcr_deps)
    release = match.group(1) if match else None
    if release != _WOFF2_RELEASE[0]:
        raise RuntimeError(f"CMake commit pin for woff2 must be updated with {release}")
    return _WOFF2_RELEASE[1]


def _normalize_version(version: str, use_v_prefix: bool) -> str:
    """Normalize a MODULE.bazel version to a git tag.

    - Strip BCR-specific suffixes like '.bcr.1'
    - Add 'v' prefix if requested and not a commit hash
    """
    # Strip .bcr.N suffix (Bazel Central Registry revision)
    version = re.sub(r"\.bcr\.\d+$", "", version)

    # Commit hashes (40 hex chars) and tags that already start with 'v' pass through
    if re.fullmatch(r"[0-9a-f]{40}", version):
        return version
    if version.startswith("v") and re.match(r"^v\d", version):
        return version

    if use_v_prefix and re.match(r"^\d+\.\d+", version):
        return f"v{version}"
    return version


def get_fetchcontent_externals() -> List[Tuple[str, str, str]]:
    """Build the FetchContent externals list, pulling versions from MODULE.bazel
    where possible and falling back to hardcoded values otherwise.

    Returns list of (name, git_url, tag_or_commit).
    """
    module_versions = extract_versions_from_module_bazel()
    result: List[Tuple[str, str, str]] = []

    for module_name, (
        fc_name,
        git_url,
        expected_release,
        commit,
    ) in _MODULE_TO_FETCHCONTENT.items():
        version = module_versions.get(module_name)
        if version is None:
            print(f"WARNING: Could not find version for '{module_name}' in MODULE.bazel")
            continue

        use_v_prefix = expected_release.startswith("v")
        normalized = _normalize_version(version, use_v_prefix)
        if normalized != expected_release:
            raise RuntimeError(
                f"CMake commit pin for {module_name} must be updated with {normalized}"
            )
        result.append((fc_name, git_url, commit))

    # Add hardcoded entries
    for fc_name, git_url, revision in _HARDCODED_FETCHCONTENT.values():
        result.append((fc_name, git_url, revision))

    # Sort for deterministic output
    result.sort(key=lambda x: x[0])

    return result


#
# Helper functions
#


def _run_bazel(args: List[str]) -> str:
    """Run a Bazel command and return stdout (stripped)."""
    try:
        return subprocess.check_output(
            BAZEL_PREFIX + args,
            text=True,
            stderr=subprocess.PIPE,
        ).strip()
    except subprocess.CalledProcessError as exc:
        cmd_str = " ".join(BAZEL_PREFIX + args)
        raise RuntimeError(f"Bazel command failed:\n  {cmd_str}\n{exc.stderr}") from exc


_CMAKE_LEAF_TARGET_PATTERNS = (
    "//:donner",
)
_CMAKE_LEAF_TARGET_EXPRESSION = "(" + " + ".join(_CMAKE_LEAF_TARGET_PATTERNS) + ")"
_CQUERY_TARGET_EXPRESSION = (
    'kind(".*cc_.*|embed_resources_generate_header|packaged_resources_generate", '
    f"deps({_CMAKE_LEAF_TARGET_EXPRESSION}))"
)


@dataclass
class ConfiguredTargetInfo:
    """Resolved attrs for one target in one Bazel configuration."""

    label: str
    package: str
    name: str
    kind: str
    attrs: Dict[str, Any]
    compatible: bool


@dataclass
class CMakeTarget:
    """Merged CMake target data across the sampled Bazel configurations."""

    label: str
    package: str
    name: str
    kind: str
    configs: Set[str]
    values: Dict[str, Dict[str, Set[str]]]
    resource_attrs: Optional[Dict[str, Any]] = None


_RESOURCE_KINDS = {"embed_resources", "packaged_resources"}

_cmake_targets_cache: Optional[Dict[str, CMakeTarget]] = None


def _normalize_rule_kind(rule_class: str) -> Optional[str]:
    """Map a Bazel rule class from cquery output to the generator's target kind."""
    if rule_class.endswith("packaged_resources_generate"):
        return "packaged_resources"
    if rule_class.endswith("embed_resources_generate_header"):
        return "embed_resources"
    if rule_class.endswith("cc_library"):
        return "cc_library"
    if rule_class.endswith("cc_binary"):
        return "cc_binary"
    if rule_class.endswith("cc_test"):
        return "cc_test"
    return None


def _split_build_attrs(body: str) -> Dict[str, Any]:
    """Parse the small Python-like attr syntax from `bazel cquery --output=build`."""
    attrs: Dict[str, Any] = {}
    current_key: Optional[str] = None
    current_value: List[str] = []
    bracket_depth = 0

    def finish_attr() -> None:
        nonlocal current_key, current_value, bracket_depth
        if current_key is None:
            return
        raw_value = "\n".join(current_value).strip()
        if raw_value.endswith(","):
            raw_value = raw_value[:-1].rstrip()
        try:
            attrs[current_key] = ast.literal_eval(raw_value)
        except (SyntaxError, ValueError):
            attrs[current_key] = raw_value.strip('"')
        current_key = None
        current_value = []
        bracket_depth = 0

    for line in body.splitlines():
        stripped = line.strip()
        if not stripped:
            continue

        if current_key is None:
            if " = " not in stripped:
                continue
            key, value = stripped.split(" = ", 1)
            current_key = key
            current_value = [value]
        else:
            current_value.append(stripped)

        bracket_depth += stripped.count("[") - stripped.count("]")
        if bracket_depth <= 0 and stripped.endswith(","):
            finish_attr()

    finish_attr()
    return attrs


def _package_from_build_comment(comment: str, workspace: Path) -> Optional[str]:
    """Extract a Bazel package path from a cquery `# /path/BUILD.bazel` comment."""
    location = comment.removeprefix("# ").split(":", 1)[0]
    path = Path(location)
    try:
        rel = path.relative_to(workspace)
    except ValueError:
        return None
    if rel.name != "BUILD.bazel":
        return None
    return "" if rel.parent == Path(".") else rel.parent.as_posix()


def _is_compatible(attrs: Dict[str, Any]) -> bool:
    target_compatible_with = attrs.get("target_compatible_with", [])
    if not isinstance(target_compatible_with, list):
        return True
    return "@platforms//:incompatible" not in target_compatible_with


def _parse_cquery_build_output(output: str, workspace: Path) -> List[ConfiguredTargetInfo]:
    """Parse configured target attrs from `bazel cquery --output=build`."""
    pattern = re.compile(
        r"^(# /[^\n]+/BUILD\.bazel:\d+:\d+)\n([A-Za-z0-9_]+)\(\n(.*?)^\)\n",
        re.MULTILINE | re.DOTALL,
    )
    result: List[ConfiguredTargetInfo] = []
    for match in pattern.finditer(output):
        package = _package_from_build_comment(match.group(1), workspace)
        if package is None:
            continue

        kind = _normalize_rule_kind(match.group(2))
        if kind is None:
            continue

        attrs = _split_build_attrs(match.group(3))
        name = str(attrs.get("name", ""))
        if not name:
            continue

        if kind == "embed_resources":
            name = str(attrs.get("generator_name", name.removesuffix("_header_gen")))
        elif kind == "packaged_resources":
            name = str(attrs.get("resource_name", name.removesuffix("_resource_gen")))

        label = f"//{package}:{name}" if package else f"//:{name}"
        result.append(
            ConfiguredTargetInfo(
                label=label,
                package=package,
                name=name,
                kind=kind,
                attrs=attrs,
                compatible=_is_compatible(attrs),
            )
        )

    return result


def _query_configured_targets(config: CMakeConfig) -> List[ConfiguredTargetInfo]:
    """Return configured target attrs for one CMake feature config."""
    args = [
        "cquery",
        _CQUERY_TARGET_EXPRESSION,
        "--output=build",
        "--//build_defs:disable_backend_test_transition=true",
        "--//build_defs:disable_perf_opt_transition=true",
        # CMake compiles each library's own sources; read them rather than shared Bazel objects.
        "--//build_defs:share_variant_neutral_compiles=false",
        # CMake does not consume Bazel precompiled headers.
        "--//build_defs/pch:mode=off",
    ]
    args.extend(config.bazel_args)
    output = _run_bazel(args)
    targets = _parse_cquery_build_output(output, Path.cwd())
    if not targets:
        raise RuntimeError(f"No C++ targets found for CMake config {config.name}")
    return targets


def _target_value_map() -> Dict[str, Dict[str, Set[str]]]:
    return {
        "srcs": {},
        "hdrs": {},
        "deps": {},
        "copts": {},
        "native_optimization_level": {},
        "defines": {},
        "local_defines": {},
        "includes": {},
        "tags": {},
        "alwayslink": {},
    }


def _normalize_dep_label(label: str) -> str:
    if label.startswith("@donner//"):
        return "//" + label.split("//", 1)[1]
    return label


def _label_to_pkg_relative_path(label: str, pkg: str) -> Optional[str]:
    prefix = f"//{pkg}:"
    if label.startswith(prefix):
        rel = label[len(prefix):]
        return str(Path(rel))
    return None


def _list_attr(attrs: Dict[str, Any], name: str) -> List[str]:
    value = attrs.get(name, [])
    if isinstance(value, list):
        return [str(item) for item in value]
    return []


def _record_values(
    target: CMakeTarget,
    attr: str,
    values: Iterable[str],
    config_name: str,
) -> None:
    dest = target.values[attr]
    for value in values:
        dest.setdefault(value, set()).add(config_name)


_MANUALLY_HANDLED_CMAKE_PACKAGES = {
    "",
    "pixelmatch-cpp17",
    "third_party",
    "third_party/stb",
    "third_party/tiny-skia-cpp",
}


def _is_skipped_package(pkg: str) -> bool:
    return pkg in _MANUALLY_HANDLED_CMAKE_PACKAGES


def _intersect_target_values_with_configs(target: CMakeTarget) -> None:
    """Drop per-attr config entries that are outside the target's configs."""
    for value_map in target.values.values():
        for value, configs in list(value_map.items()):
            configs &= target.configs
            if not configs:
                value_map.pop(value)


def _is_root_or_resource(target: CMakeTarget) -> bool:
    return target.label == "//:donner" or target.kind in _RESOURCE_KINDS


def _allowed_dependency_configs(target: CMakeTarget, targets: Dict[str, CMakeTarget]) -> Set[str]:
    allowed = set(target.configs)
    for dep, dep_configs in target.values["deps"].items():
        dep_target = targets.get(dep)
        if dep_target is not None:
            allowed -= (set(dep_configs) & target.configs) - dep_target.configs
    return allowed


def _constrain_target_configs_by_dependency_compatibility(
    targets: Dict[str, CMakeTarget],
) -> None:
    """Propagate missing configured dependencies without changing resource generation."""
    changed = True
    while changed:
        changed = False
        for target in targets.values():
            if _is_root_or_resource(target) or not target.configs:
                continue
            allowed = _allowed_dependency_configs(target, targets)
            if allowed != target.configs:
                print(f"Constraining target {target.label}: direct deps are unavailable in "
                      f"{sorted(target.configs - allowed)}")
                target.configs = allowed
                _intersect_target_values_with_configs(target)
                changed = True


def _record_resource_attrs(target: CMakeTarget, info: ConfiguredTargetInfo) -> None:
    if info.kind != "packaged_resources":
        return
    attrs = {key: info.attrs.get(key) for key in ("header_output", "ids", "srcs", "group")}
    if target.resource_attrs is not None and target.resource_attrs != attrs:
        raise RuntimeError(f"Packaged resource metadata differs across configs: {info.label}")
    target.resource_attrs = attrs


def _record_cpp_attrs(target: CMakeTarget, info: ConfiguredTargetInfo, config_name: str) -> None:
    for attr in ("srcs", "hdrs"):
        paths = [_label_to_pkg_relative_path(label, info.package) for label in _list_attr(info.attrs, attr)]
        _record_values(target, attr, (path for path in paths if path is not None), config_name)
    copts = [opt for opt in _list_attr(info.attrs, "copts")
             if not opt.startswith("-I") and not opt.startswith("-isystem")]
    _record_values(target, "copts", copts, config_name)
    speed = info.attrs.get("native_optimization_level", "")
    if speed:
        if speed not in {"O2", "O3"}:
            raise ValueError(f"Unsupported native optimization level for {info.label}: {speed}")
        _record_values(target, "native_optimization_level", [speed], config_name)

    # CMake links implementation deps like ordinary deps; Bazel only keeps their headers and
    # defines out of dependents' compile commands.
    for attr in ("deps", "implementation_deps"):
        _record_values(target, "deps", map(_normalize_dep_label, _list_attr(info.attrs, attr)),
                       config_name)
    for attr in ("defines", "local_defines", "includes", "tags"):
        _record_values(target, attr, _list_attr(info.attrs, attr), config_name)
    if info.attrs.get("alwayslink") in (True, 1):
        _record_values(target, "alwayslink", ["1"], config_name)


def _merge_configured_target(targets: Dict[str, CMakeTarget], info: ConfiguredTargetInfo,
                             config_name: str) -> None:
    existing = targets.get(info.label)
    if existing is not None and existing.kind in _RESOURCE_KINDS:
        if info.kind not in _RESOURCE_KINDS:
            return
        if existing.kind != info.kind:
            raise RuntimeError(f"Resource kind differs across configs: {info.label}")
    elif info.kind in _RESOURCE_KINDS:
        existing = None
    if existing is None:
        existing = CMakeTarget(info.label, info.package, info.name, info.kind, set(), _target_value_map())
        targets[info.label] = existing
    existing.configs.add(config_name)
    if info.kind in _RESOURCE_KINDS:
        _record_resource_attrs(existing, info)
    else:
        _record_cpp_attrs(existing, info, config_name)


def _unsupported_cmake_dep(dep: str, targets: Dict[str, CMakeTarget]) -> bool:
    if not dep.startswith("//"):
        return False
    package = dep.removeprefix("//").split(":", 1)[0]
    return (_is_skipped_package(package) or dep not in targets) and _resolve_external_dep(dep) is None


def _prune_unsupported_targets(targets: Dict[str, CMakeTarget]) -> None:
    changed = True
    while changed:
        changed = False
        for label, target in list(targets.items()):
            if _is_root_or_resource(target):
                continue
            if any(_unsupported_cmake_dep(dep, targets) for dep in target.values["deps"]):
                print(f"Skipping target {label}: depends on unsupported CMake package")
                targets.pop(label)
                changed = True


def _aggregate_configured_targets() -> Dict[str, CMakeTarget]:
    """Merge configured Bazel attrs while preserving each resource generation contract."""
    targets: Dict[str, CMakeTarget] = {}
    for config in CMAKE_CONFIGS:
        print(f"Querying configured Bazel graph for CMake config: {config.name}")
        for info in _query_configured_targets(config):
            if not info.compatible or (info.label != "//:donner" and _is_skipped_package(info.package)):
                continue
            _merge_configured_target(targets, info, config.name)
    _prune_unsupported_targets(targets)
    _constrain_target_configs_by_dependency_compatibility(targets)
    for label, target in list(targets.items()):
        if not _is_root_or_resource(target) and not target.configs:
            print(f"Skipping target {label}: no supported CMake configs remain")
            targets.pop(label)
    _prune_unsupported_targets(targets)
    return targets


def get_cmake_targets() -> Dict[str, CMakeTarget]:
    """Return all CMake-supported Bazel C++ targets, merged across configs."""
    global _cmake_targets_cache
    if _cmake_targets_cache is None:
        _cmake_targets_cache = _aggregate_configured_targets()
    return _cmake_targets_cache


def cmake_target_name(pkg: str, lib: str) -> str:
    """
    Convert a Bazel package / target name to a unique CMake target name.

    Examples
    --------
    >>> cmake_target_name("donner/svg", "svg_core")
    'donner_svg_svg_core'
    >>> cmake_target_name("", "donner")
    'donner'
    """
    pkg_rel = pkg.removeprefix("donner/").replace("/", "_")
    if not pkg_rel:  # root package
        return "donner" if lib == "donner" else f"donner_{lib}"

    base = f"donner_{pkg_rel}"
    return f"{base}_{lib}"


_CONDITION_VARIABLES: Tuple[Tuple[str, str], ...] = (
    ("DONNER_TEXT", "text"),
    ("DONNER_TEXT_FULL", "text_full"),
    ("DONNER_FILTERS", "filters"),
    ("DONNER_THREADING", "threading"),
)


def _config_matches_term(config: CMakeConfig, term: Tuple[Optional[bool], ...]) -> bool:
    for index, (_, attr_name) in enumerate(_CONDITION_VARIABLES):
        expected = term[index]
        if expected is None:
            continue
        if getattr(config, attr_name) != expected:
            return False
    return True


def _term_to_condition(term: Tuple[Optional[bool], ...]) -> str:
    parts: List[str] = []
    for index, (cmake_name, _) in enumerate(_CONDITION_VARIABLES):
        expected = term[index]
        if expected is None:
            continue
        parts.append(cmake_name if expected else f"NOT {cmake_name}")
    if not parts:
        return "TRUE"
    if len(parts) == 1:
        return parts[0]
    return " AND ".join(f"({part})" if part.startswith("NOT ") else part for part in parts)


def _candidate_terms(
    requested: FrozenSet[str],
) -> List[Tuple[Tuple[Optional[bool], ...], FrozenSet[str]]]:
    """Every condition term whose sampled configs are a nonempty subset of ``requested``."""
    candidates: List[Tuple[Tuple[Optional[bool], ...], FrozenSet[str]]] = []
    for term in itertools.product((None, False, True), repeat=len(_CONDITION_VARIABLES)):
        covered = frozenset(
            config.name
            for config in CMAKE_CONFIGS
            if _config_matches_term(config, term)
        )
        if covered and covered.issubset(requested):
            candidates.append((term, covered))
    return candidates


def _condition_for_config_names(config_names: Iterable[str]) -> Optional[str]:
    """Return a compact CMake condition for a set of sampled config names.

    ``None`` means the item is present in every supported config and does not
    need a guard. ``FALSE`` means the item should never be emitted.
    """
    requested = frozenset(config_names)
    if requested == _ALL_CONFIG_NAMES:
        return None
    if not requested:
        return "FALSE"

    candidates = _candidate_terms(requested)
    candidates.sort(key=lambda item: (sum(value is not None for value in item[0]), _term_to_condition(item[0])))

    best: Optional[Tuple[int, int, int, Tuple[str, ...]]] = None

    def search(index: int, covered: FrozenSet[str], terms: Tuple[Tuple[Optional[bool], ...], ...]) -> None:
        nonlocal best
        if covered == requested:
            rendered = tuple(_term_to_condition(term) for term in terms)
            score = (
                len(terms),
                sum(sum(value is not None for value in term) for term in terms),
                len(" OR ".join(rendered)),
            )
            if best is None or score < best[:3]:
                best = (*score, rendered)
            return
        if index >= len(candidates):
            return
        if best is not None and len(terms) >= best[0]:
            return

        for next_index in range(index, len(candidates)):
            term, term_configs = candidates[next_index]
            if term_configs.issubset(covered):
                continue
            search(next_index + 1, frozenset(covered | term_configs), terms + (term,))

    search(0, frozenset(), tuple())
    if best is None:
        return " OR ".join(
            f"({_term_to_condition(tuple(getattr(config, attr) for _, attr in _CONDITION_VARIABLES))})"
            for config in CMAKE_CONFIGS
            if config.name in requested
        )

    rendered_terms = best[3]
    if len(rendered_terms) == 1:
        return rendered_terms[0]
    return " OR ".join(f"({term})" for term in rendered_terms)


_WOFF2_CMAKE_TARGETS = {
    "donner_base_fonts_woff2_parser",
    "donner_base_fonts_woff2_parser_tests",
    "woff2dec",
}


def _condition_for_target(target: CMakeTarget) -> Optional[str]:
    """Return the CMake condition guarding a target declaration."""
    cmake_name = cmake_target_name(target.package, target.name)
    if cmake_name in _WOFF2_CMAKE_TARGETS:
        return "DONNER_TEXT_WOFF2"
    return _condition_for_config_names(target.configs)


def _condition_for_item(
    target: CMakeTarget,
    item: str,
    item_configs: Set[str],
) -> Optional[str]:
    """Return a CMake guard for a source, define, or dep on ``target``."""
    if item == "DONNER_TEXT_WOFF2_ENABLED" or item in _WOFF2_CMAKE_TARGETS:
        return "DONNER_TEXT_WOFF2"
    if item_configs == target.configs:
        return None
    return _condition_for_config_names(item_configs)


def _targets_by_cmake_name(targets: Dict[str, CMakeTarget]) -> Dict[str, CMakeTarget]:
    """Return CMake target name -> merged Bazel target metadata."""
    return {
        cmake_target_name(target.package, target.name): target
        for label, target in targets.items()
        if label != "//:donner"
    }


def _condition_for_dep(
    target: CMakeTarget,
    dep_name: str,
    dep_configs: Set[str],
    targets_by_cmake_name: Dict[str, CMakeTarget],
) -> Optional[str]:
    """Return the CMake guard for linking ``target`` to ``dep_name``.

    Direct Bazel deps may still appear in configured attrs even when the dep
    target is incompatible in that config. Intersect the edge's configs with
    the referenced target's configs so CMake does not emit an unconditional
    link to a target that is declared behind an option guard.
    """
    effective_configs = set(dep_configs)
    dep_target = targets_by_cmake_name.get(dep_name)
    dep_condition: Optional[str] = None
    if dep_target is not None:
        effective_configs &= dep_target.configs
        if not effective_configs:
            return "FALSE"
        dep_condition = _condition_for_target(dep_target)

    edge_condition = _condition_for_item(target, dep_name, effective_configs)
    if dep_condition is None or edge_condition == dep_condition:
        return edge_condition
    if edge_condition is None:
        return dep_condition
    if edge_condition == "FALSE" or dep_condition == "FALSE":
        return "FALSE"
    return f"({edge_condition}) AND ({dep_condition})"


def _values_for_target(
    target: CMakeTarget,
    attr: str,
) -> Tuple[List[str], List[Tuple[str, str]]]:
    """Split target attr values into unconditional and conditional lists."""
    fixed: List[str] = []
    conditional: List[Tuple[str, str]] = []
    for value, configs in sorted(target.values[attr].items()):
        condition = _condition_for_item(target, value, configs)
        if attr == "copts":
            value = _cmake_compile_option(value)
        if condition is None:
            fixed.append(value)
        elif condition != "FALSE":
            conditional.append((value, condition))
    return fixed, conditional


#
# CMake generation helpers
#

def write_library(
    f,
    name: str,
    srcs: List[str],
    hdrs: List[str],
    alwayslink: bool = False,
) -> None:
    """Emit a CMake library target (PUBLIC, OBJECT+alwayslink, or INTERFACE) to file *f*."""
    if srcs:  # Concrete library
        if alwayslink:
            f.write(f"add_library({name} OBJECT\n")
        else:
            f.write(f"add_library({name}\n")
        for path in srcs + hdrs:
            f.write(f"  {path}\n")
        f.write(")\n")
        if alwayslink:
            f.write(f"target_sources({name} INTERFACE $<TARGET_OBJECTS:{name}>)\n")
        f.write(f"target_include_directories({name} PUBLIC ${{PROJECT_SOURCE_DIR}})\n")
        f.write(
            f"set_target_properties({name} PROPERTIES CXX_STANDARD 20 "
            "CXX_STANDARD_REQUIRED YES POSITION_INDEPENDENT_CODE YES)\n"
        )
        f.write(f"target_compile_options({name} PRIVATE -fno-exceptions)\n")
    else:  # Header-only
        f.write(f"add_library({name} INTERFACE)\n")
        if hdrs:
            f.write(f"target_sources({name} INTERFACE\n")
            for p in hdrs:
                f.write(f"  {p}\n")
            f.write(")\n")
        f.write(f"target_include_directories({name} INTERFACE ${{PROJECT_SOURCE_DIR}})\n")
        f.write(f"target_compile_options({name} INTERFACE -fno-exceptions)\n")


#
# Step 1: top-level CMakeLists.txt
#


@dataclass
class EmbedInfo:
    package: str
    name: str
    header_output: str
    resources: Dict[str, str]

def get_embed_info(target_label: str) -> EmbedInfo:
    """
    Extract embed_resources information from a Bazel target label.

    Returns an EmbedInfo object containing the package, name, header output,
    and resources dictionary.
    """
    pkg, main_name = target_label.removeprefix("//").split(":", 1)

    repro_name = main_name + "_repro_json"
    repro_label = f"//{pkg}:{repro_name}"

    # Extract header_output and resources (from the repro json output).
    _run_bazel(["build", repro_label])

    repro_filename = _run_bazel(
        [
            "cquery",
            repro_label,
            "--output=files",
        ]
    ).strip().strip('"')

    if not repro_filename:
        raise RuntimeError(
            f"Could not determine header_output for {repro_label}"
        )

    # Read the repro file to extract the header_output and resources
    try:
        with open(repro_filename, "r") as f:
            repro_data = json.load(f)

        header_output = repro_data["header_output"]
        resources = repro_data["resources"]

        return EmbedInfo(pkg, main_name, header_output, resources)
    except (FileNotFoundError, json.JSONDecodeError, KeyError) as e:
        raise RuntimeError(f"Failed to parse repro file for //{pkg}:{main_name}: {e}")


def generate_root(output_dir: Path = Path(".")) -> None:
    """Create the project-root CMakeLists.txt."""
    path = output_dir / "CMakeLists.txt"
    with path.open("w") as f:
        f.write("cmake_minimum_required(VERSION 3.20)\n")
        f.write("project(donner LANGUAGES C CXX)\n\n")
        f.write("set(CMAKE_CXX_STANDARD 20)\n")
        f.write("set(CMAKE_CXX_STANDARD_REQUIRED ON)\n\n")
        # Force static libraries - template specializations are spread across
        # libraries and resolved at binary link time (like Bazel).
        f.write("set(BUILD_SHARED_LIBS OFF CACHE BOOL \"\" FORCE)\n\n")
        f.write("include(FetchContent)\n\n")

        # ── Feature options (mirror Bazel flags) ───────────────────────
        f.write("# Feature options (mirror Bazel flags)\n")
        f.write("set(DONNER_RENDERER_BACKEND \"tiny_skia\" CACHE STRING\n")
        f.write("    \"Renderer backend: 'tiny_skia' (default)\")\n")
        f.write("option(DONNER_TEXT \"Enable text rendering (stb_truetype)\" ON)\n")
        f.write("option(DONNER_TEXT_FULL \"Enable full text rendering: FreeType + HarfBuzz\" OFF)\n")
        f.write("option(DONNER_TEXT_WOFF2 \"Enable WOFF2 font support (requires DONNER_TEXT)\" ON)\n")
        f.write("option(DONNER_FILTERS \"Enable SVG filter effects\" ON)\n")
        f.write("option(DONNER_THREADING \"Run the task scheduler on worker threads; OFF compiles "
                "threading out\" ON)\n\n")

        # Validation
        f.write("# Validate options\n")
        f.write("if(NOT DONNER_RENDERER_BACKEND STREQUAL \"tiny_skia\")\n")
        f.write("  message(FATAL_ERROR \"DONNER_RENDERER_BACKEND must be 'tiny_skia', got '${DONNER_RENDERER_BACKEND}'\")\n")
        f.write("endif()\n")
        f.write("if(DONNER_TEXT_WOFF2 AND NOT DONNER_TEXT)\n")
        f.write("  message(FATAL_ERROR \"DONNER_TEXT_WOFF2 requires DONNER_TEXT to be ON\")\n")
        f.write("endif()\n")
        f.write("if(DONNER_TEXT_FULL AND NOT DONNER_TEXT)\n")
        f.write("  message(FATAL_ERROR \"DONNER_TEXT_FULL requires DONNER_TEXT to be ON\")\n")
        f.write("endif()\n\n")

        f.write("if(DONNER_THREADING)\n")
        f.write("  find_package(Threads REQUIRED)\n")
        f.write("endif()\n\n")

        f.write("set(BUILD_GMOCK ON CACHE BOOL \"\" FORCE)\n\n")

        # External dependencies via FetchContent (versions from MODULE.bazel)
        externals = get_fetchcontent_externals()
        for name, repo, revision in externals:
            f.write(f"FetchContent_Declare(\n  {name}\n  GIT_REPOSITORY {repo}\n")
            f.write(f"  GIT_TAG        {revision}\n)\n")
            f.write(f"FetchContent_MakeAvailable({name})\n\n")

        sheenbidi_version = extract_versions_from_module_bazel()["sheenbidi"]
        if sheenbidi_version != "3.0.0":
            raise RuntimeError("Update the SheenBidi archive hash with its module version")
        f.write("if(DONNER_TEXT)\n")
        # A function scopes upstream's generic option names and C++ settings.
        f.write("function(donner_fetch_sheenbidi)\n")
        for option, value in (
            ("BUILD_TESTING", "OFF"), ("BUILD_GENERATOR", "OFF"),
            ("SB_CONFIG_EXPERIMENTAL_TEXT_API", "OFF"), ("SB_CONFIG_UNITY", "ON"),
            ("ENABLE_COVERAGE", "OFF"), ("ENABLE_ASAN", "OFF"), ("ENABLE_UBSAN", "OFF"),
        ):
            f.write(f"  set({option} {value})\n")
        f.write(
            "  FetchContent_Declare(sheenbidi\n"
            f"    URL https://github.com/Tehreer/SheenBidi/archive/refs/tags/v{sheenbidi_version}.tar.gz\n"
            "    URL_HASH SHA256=86c56014034739ba39a24c23eb00323b0bf6f737354f665786015fca842af786\n"
            "  )\n"
            "  FetchContent_MakeAvailable(sheenbidi)\n"
            "endfunction()\n"
            "donner_fetch_sheenbidi()\n"
            "endif() # DONNER_TEXT\n\n"
        )

        # Build / install rules for STB (header-only + impl)
        f.write("# STB libraries (locally vendored)\n")
        f.write(
            "add_library(stb_image third_party/stb/stb_image_impl.cc "
            "third_party/stb/stb_image.h)\n"
        )
        f.write(
            "target_include_directories(stb_image PUBLIC "
            "${PROJECT_SOURCE_DIR}/third_party)\n"
        )
        f.write(
            "set_target_properties(stb_image PROPERTIES CXX_STANDARD 20 "
            "CXX_STANDARD_REQUIRED YES POSITION_INDEPENDENT_CODE YES)\n"
        )

        f.write(
            "add_library(stb_image_write third_party/stb/stb_image_write_impl.cc "
            "third_party/stb/stb_image_write.h)\n"
        )
        f.write(
            "target_include_directories(stb_image_write PUBLIC "
            "${PROJECT_SOURCE_DIR}/third_party)\n"
        )
        f.write(
            "set_target_properties(stb_image_write PROPERTIES CXX_STANDARD 20 "
            "CXX_STANDARD_REQUIRED YES POSITION_INDEPENDENT_CODE YES)\n"
        )
        f.write(
            "target_compile_options(stb_image_write PRIVATE "
            "$<$<NOT:$<CONFIG:Debug>>:-O2>)\n"
        )

        # ── stb_truetype (locally vendored) ────────────────────────────
        f.write(
            "add_library(stb_truetype third_party/stb/stb_truetype_impl.cc "
            "third_party/stb/stb_truetype.h)\n"
        )
        f.write(
            "target_include_directories(stb_truetype PUBLIC "
            "${PROJECT_SOURCE_DIR}/third_party)\n"
        )
        f.write(
            "set_target_properties(stb_truetype PROPERTIES CXX_STANDARD 20 "
            "CXX_STANDARD_REQUIRED YES POSITION_INDEPENDENT_CODE YES)\n"
        )

        # ── tiny-skia-cpp (needed when backend=tiny_skia OR filters are on) ──
        f.write(f"if({_TINY_SKIA} OR DONNER_FILTERS)\n")
        f.write("# tiny-skia-cpp rendering backend\n")
        f.write("add_subdirectory(third_party/tiny-skia-cpp)\n")
        f.write("endif()\n\n")

        # ── brotli + woff2 (only when WOFF2 is enabled) ───────────────
        f.write("if(DONNER_TEXT_WOFF2)\n")
        f.write("# brotli compression (required by woff2)\n")
        f.write(
            "FetchContent_Declare(brotli\n"
            "  URL https://github.com/google/brotli/archive/refs/tags/v1.2.1.tar.gz\n"
            "  URL_HASH SHA256=98d35d11a78dc453aebb7d10c3748f3f73ff78c8267c0dc697b8631f67bf7e8f\n"
            # CMake 3.20 preserves archive timestamps; new object paths prevent stale decoders.
            '  SOURCE_DIR "${FETCHCONTENT_BASE_DIR}/brotli-1.2.1-src"\n'
            '  BINARY_DIR "${FETCHCONTENT_BASE_DIR}/brotli-1.2.1-build"\n'
            ")\n"
        )
        f.write("FetchContent_MakeAvailable(brotli)\n")
        # Satisfy woff2's find_package(BrotliDec) / find_package(BrotliEnc)
        f.write("set(BROTLIDEC_FOUND TRUE CACHE BOOL \"\" FORCE)\n")
        f.write("set(BROTLIDEC_INCLUDE_DIRS \"${brotli_SOURCE_DIR}/c/include\" CACHE PATH \"\" FORCE)\n")
        f.write("set(BROTLIDEC_LIBRARIES brotlidec CACHE STRING \"\" FORCE)\n")
        f.write("set(BROTLIENC_FOUND TRUE CACHE BOOL \"\" FORCE)\n")
        f.write("set(BROTLIENC_INCLUDE_DIRS \"${brotli_SOURCE_DIR}/c/include\" CACHE PATH \"\" FORCE)\n")
        f.write("set(BROTLIENC_LIBRARIES brotlienc CACHE STRING \"\" FORCE)\n")

        f.write("# woff2 font decoding\n")
        f.write("set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING \"\" FORCE)\n")
        woff2_commit = woff2_fetchcontent_commit(
            (_find_module_bazel().parent / "third_party" / "bazel" / "non_bcr_deps.bzl").read_text()
        )
        f.write(
            "FetchContent_Declare(woff2\n"
            "  GIT_REPOSITORY https://github.com/google/woff2.git\n"
            f"  GIT_TAG        {woff2_commit}\n"
            "  PATCH_COMMAND ${CMAKE_COMMAND}\n"
            "    \"-DSOURCE_DIR=<SOURCE_DIR>\"\n"
            "    \"-DPATCH_FILE=${CMAKE_CURRENT_SOURCE_DIR}/third_party/woff2_bounded_decode.patch\"\n"
            "    -P \"${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/apply_woff2_patch.cmake\"\n"
            ")\n"
        )
        f.write("FetchContent_MakeAvailable(woff2)\n")
        # woff2 uses include_directories() which isn't transitive; fix it.
        f.write("target_include_directories(woff2dec PUBLIC ${woff2_SOURCE_DIR}/include)\n")
        f.write("endif() # DONNER_TEXT_WOFF2\n\n")

        # ── FreeType + HarfBuzz (only when text_full is enabled) ──────────
        f.write(f"if({_TEXT_FULL})\n")
        f.write("find_package(PkgConfig REQUIRED)\n")
        f.write("pkg_check_modules(FREETYPE REQUIRED freetype2)\n")
        f.write("pkg_check_modules(HARFBUZZ REQUIRED harfbuzz)\n")
        f.write("endif() # DONNER_TEXT_FULL\n\n")

        # Symlink hack for rules_cc runfiles
        f.write(
            "execute_process(COMMAND ${CMAKE_COMMAND} -E create_symlink "
            "${rules_cc_SOURCE_DIR} ${CMAKE_BINARY_DIR}/rules_cc "
            "RESULT_VARIABLE _ignored)\n"
        )
        f.write(
            "add_library(rules_cc_runfiles "
            "${rules_cc_SOURCE_DIR}/cc/runfiles/runfiles.cc)\n"
        )
        f.write("target_include_directories(rules_cc_runfiles PUBLIC ${CMAKE_BINARY_DIR})\n\n")

        # Python3 is needed for embed_resources custom commands.
        f.write("find_package(Python3 REQUIRED)\n\n")

        # Add generated subdirectories.
        #
        # Discover every internal Bazel package that contains at least one C++
        # target and emit a corresponding add_subdirectory() line.  This keeps
        # the root CMakeLists.txt in sync with the Bazel graph instead of
        # relying on a hand-maintained list.
        discovered_pkgs = {
            target.package
            for label, target in get_cmake_targets().items()
            if label != "//:donner" and target.kind not in _RESOURCE_KINDS
        } | {
            target.package
            for label, target in get_cmake_targets().items()
            if label != "//:donner" and target.kind in _RESOURCE_KINDS
        }

        # Skip third-party packages that are handled manually elsewhere.
        discovered_pkgs = {pkg for pkg in discovered_pkgs if not _is_skipped_package(pkg)}

        for pkg in sorted(discovered_pkgs):
            f.write(f"add_subdirectory({pkg})\n")
        f.write("\n")


def _sanitize(name: str) -> str:
    return "".join(ch if ch.isalnum() else "_" for ch in name)


def _emit_embed_resources(f, pkg: str, info: EmbedInfo) -> None:
    var_prefix = _sanitize(info.name).upper()
    out_dir = f"${{{var_prefix}_OUT}}"
    f.write(f"# embed_resources({info.name})\n")
    # 1. Variables and directories.
    for var, src in info.resources.items():
        f.write(f'set({var.upper()} ${{PROJECT_SOURCE_DIR}}/{pkg}/{src})\n')
    f.write(f'set({var_prefix}_INCLUDE_DIR ${{CMAKE_CURRENT_BINARY_DIR}}/{info.name})\n')
    f.write(
        f'set({var_prefix}_OUT ${{CMAKE_CURRENT_BINARY_DIR}}/{info.name}/embed_resources)\n'
    )
    f.write(f"file(MAKE_DIRECTORY {out_dir})\n")

    # 2. Custom command that runs tools/embed_resources.py.
    outputs = [
        f"{out_dir}/{_sanitize(Path(src).name)}.cpp" for src in info.resources.values()
    ]
    outputs.append(f"{out_dir}/{Path(info.header_output).name}")

    cmd = (
        f"${{Python3_EXECUTABLE}} ${{PROJECT_SOURCE_DIR}}/tools/embed_resources.py "
        f"--out {out_dir} --header {Path(info.header_output).name} "
        + " ".join(f"{k}=${{{k.upper()}}}" for k in info.resources)
    )

    f.write("add_custom_command(\n")
    f.write("  OUTPUT " + " ".join(outputs) + "\n")
    f.write(f"  COMMAND {cmd}\n")
    f.write(
        "  DEPENDS "
        + " ".join(f"${{{k.upper()}}}" for k in info.resources)
        + " ${PROJECT_SOURCE_DIR}/tools/embed_resources.py\n"
    )
    f.write(f'  COMMENT "Embedding {info.name}"\n  VERBATIM)\n')

    # 3. Object library that other targets can link against.
    tgt_name = cmake_target_name(pkg, info.name)
    f.write(f"add_library({tgt_name} {' '.join(outputs[:-1])})\n")
    f.write(
        f"target_include_directories({tgt_name} PUBLIC ${{{var_prefix}_INCLUDE_DIR}})\n"
    )
    f.write(
        f"set_target_properties({tgt_name} PROPERTIES "
        "CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES POSITION_INDEPENDENT_CODE YES)\n"
    )
    f.write("target_compile_options(" + tgt_name + " PRIVATE -fno-exceptions)\n\n")

#
# Step 2: Generate per-package CMakeLists.txt
#

def _resource_relative_path(value: str) -> str:
    """Validate a source-controlled resource path before emitting build commands."""
    if not isinstance(value, str) or not value or value.startswith("/"):
        raise RuntimeError("Invalid packaged resource path")
    if any(part in ("", ".", "..") for part in value.split("/")):
        raise RuntimeError("Invalid packaged resource path")
    if any(char in value for char in '\\;"${}\n\r'):
        raise RuntimeError("Invalid packaged resource path")
    return value


def _emit_packaged_resources(f, target: CMakeTarget) -> None:
    """Generate metadata and deployable external data without compiling payload arrays."""
    attrs = target.resource_attrs or {}
    header = _resource_relative_path(attrs.get("header_output"))
    ids, sources, group = attrs.get("ids"), attrs.get("srcs"), attrs.get("group")
    if (not isinstance(ids, list) or not isinstance(sources, list) or not ids
            or len(ids) != len(sources) or len(set(ids)) != len(ids)
            or not isinstance(group, str) or not re.fullmatch(r"[a-z-]+", group)):
        raise RuntimeError("Invalid packaged resource metadata")
    resources = []
    for identity, source in zip(ids, sources):
        match = re.fullmatch(r"//([^:]*):(.+)", source) if isinstance(source, str) else None
        if not isinstance(identity, str) or not re.fullmatch(r"k[A-Za-z0-9]+", identity) or not match:
            raise RuntimeError("Invalid packaged resource source")
        source_path = "/".join(part for part in match.groups() if part)
        resources.append({"id": identity, "source": "${PROJECT_SOURCE_DIR}/" +
                          _resource_relative_path(source_path)})
    request = json.dumps(dict(group=group, runfilesRoot="", resources=resources), sort_keys=True)
    request = request.replace("\\", "\\\\").replace('"', '\\"')
    prefix = _sanitize(target.name).upper() + "_RESOURCE"
    include_dir = "${" + prefix + "_DIR}"
    tree = include_dir + "/donner-assets"
    header_path = include_dir + "/" + header
    manifest = tree + "/manifest.json"
    request_path = include_dir + "/request.json"
    cmake_name = cmake_target_name(target.package, target.name)
    generator = "${PROJECT_SOURCE_DIR}/build_defs/packaged_resources.py"
    f.write(f'set({prefix}_DIR "${{CMAKE_CURRENT_BINARY_DIR}}/{target.name}")\n')
    f.write(f'file(MAKE_DIRECTORY "{include_dir}/{Path(header).parent}")\n')
    f.write(f'file(GENERATE OUTPUT "{request_path}" CONTENT "{request}")\n')
    f.write(f'add_custom_command(OUTPUT "{header_path}" "{manifest}"\n')
    f.write(f'  COMMAND ${{CMAKE_COMMAND}} -E rm -rf "{tree}"\n')
    f.write(f'  COMMAND ${{Python3_EXECUTABLE}} "{generator}" --request "{request_path}" '
            f'--header "{header_path}" --output "{tree}"\n')
    dependencies = " ".join('"' + resource["source"] + '"' for resource in resources)
    f.write(f'  DEPENDS {dependencies} "{request_path}" "{generator}"\n  VERBATIM)\n')
    f.write(f'add_custom_target({cmake_name}_resource_data DEPENDS "{header_path}" "{manifest}")\n')
    f.write(f'add_library({cmake_name} INTERFACE)\n')
    f.write(f'add_dependencies({cmake_name} {cmake_name}_resource_data)\n')
    f.write(f'target_include_directories({cmake_name} INTERFACE "{include_dir}")\n')
    f.write(f'target_link_libraries({cmake_name} INTERFACE donner_base_packaged_resource)\n')
    f.write(f'set_property(TARGET {cmake_name} PROPERTY DONNER_RESOURCE_DIRECTORY "{tree}")\n\n')


def _scope_for_target(kind: str, has_concrete_sources: bool) -> str:
    if kind in {"cc_binary", "cc_test"}:
        return "PRIVATE"
    return "PUBLIC" if has_concrete_sources else "INTERFACE"


def _cmake_compile_option(option: str) -> str:
    """Keep positive Clang evaluator budgets local to compatible CMake compilers."""
    if re.fullmatch(r"-fconstexpr-steps=[1-9][0-9]*", option):
        return f"$<$<CXX_COMPILER_ID:Clang,AppleClang>:{option}>"
    return option


def _compile_option_scope(kind: str, has_concrete_sources: bool) -> str:
    if kind in {"cc_binary", "cc_test"}:
        return "PRIVATE"
    return "PRIVATE" if has_concrete_sources else "INTERFACE"


def _include_scope(kind: str, has_concrete_sources: bool) -> str:
    if kind in {"cc_binary", "cc_test"}:
        return "PRIVATE"
    return "PUBLIC" if has_concrete_sources else "INTERFACE"


def _resolve_cmake_dep(dep: str) -> Optional[ExternalDepResolution]:
    """Map a Bazel dep label to a CMake target/system/ignore resolution."""
    external = _resolve_external_dep(dep)
    if external is not None:
        return external

    if dep.startswith("//"):
        pkg, name = dep.removeprefix("//").split(":", 1)
        return ExternalDepResolution("target", cmake_target_name(pkg, name))

    msg = f"Unmapped external dep: {dep}"
    if msg not in _unmapped_deps:
        _unmapped_deps.append(msg)
        print(f"WARNING: {msg}")
    return None


def _write_guarded_line(f, condition: Optional[str], line: str) -> None:
    if condition is None:
        f.write(line)
    else:
        f.write(f"if({condition})\n")
        f.write(f"  {line}")
        f.write("endif()\n")


# The library every threading-dependent target reaches; it carries the thread library link.
_THREADING_CONFIG_TARGET = "donner_base_threading_config"


def _emit_threading_link(f, cmake_name: str, scope: str) -> None:
    """Link the platform thread library to the threading configuration when threading is on.

    Bazel links it implicitly; CMake needs it named, and only when threading is compiled in.
    """
    if cmake_name == _THREADING_CONFIG_TARGET:
        _write_guarded_line(
            f, "DONNER_THREADING", f"target_link_libraries({cmake_name} {scope} Threads::Threads)\n")


def _emit_links_and_system_includes(
    f,
    target: CMakeTarget,
    cmake_name: str,
    scope: str,
    targets_by_cmake_name: Dict[str, CMakeTarget],
) -> None:
    """Emit target_link_libraries and pkg-config include dirs for a target."""
    linked_targets: Dict[Tuple[str, Optional[str]], None] = {}
    system_includes: Dict[Tuple[str, Optional[str]], None] = {}

    for dep, configs in sorted(target.values["deps"].items()):
        resolution = _resolve_cmake_dep(dep)
        if resolution is None or resolution.kind == "ignore":
            continue

        condition = _condition_for_dep(
            target,
            resolution.value or dep,
            configs,
            targets_by_cmake_name,
        )
        if condition == "FALSE":
            continue
        if resolution.kind == "target":
            if resolution.value == cmake_name:
                continue
            linked_targets[(resolution.value or "", condition)] = None
        elif resolution.kind == "system":
            linked_targets[(resolution.value or "", condition)] = None
            if resolution.include_dirs:
                system_includes[(resolution.include_dirs, condition)] = None

    for dep, condition in linked_targets:
        _write_guarded_line(
            f,
            condition,
            f"target_link_libraries({cmake_name} {scope} {dep})\n",
        )

    for include_dirs, condition in system_includes:
        _write_guarded_line(
            f,
            condition,
            f"target_include_directories({cmake_name} PUBLIC {include_dirs})\n",
        )


@dataclass
class _TargetEmission:
    """Precomputed values for emitting one mirrored CMake target."""

    target: CMakeTarget
    pkg: str
    cmake_name: str
    bazel_label: str
    kind: str
    hdrs: List[str]
    srcs: List[str]
    extracted_cond_srcs: List[Tuple[str, str]]
    copts: List[str]
    cond_copts: List[Tuple[str, str]]
    includes: List[str]
    cond_includes: List[Tuple[str, str]]
    defines: List[str]
    cond_defines: List[Tuple[str, str]]
    local_defines: List[str]
    cond_local_defines: List[Tuple[str, str]]
    condition: Optional[str]
    scope: str
    option_scope: str
    include_scope: str
    alwayslink: bool = False


def _apply_native_speed_policy(target: CMakeTarget, copts, conditional_copts, has_sources):
    """Keep the declared speed level effective despite sorting and CMake option deduplication."""
    if not target.values.get("native_optimization_level"):
        return copts, conditional_copts
    levels, conditional_levels = _values_for_target(target, "native_optimization_level")
    optimization = re.compile(r"-O(?:[0-3sgz]|fast)$")
    copts = [opt for opt in copts if not optimization.fullmatch(opt)]
    conditional_copts = [(opt, condition) for opt, condition in conditional_copts
                         if not optimization.fullmatch(opt)]
    if has_sources:
        copts.extend("-" + level for level in levels)
        conditional_copts.extend(("-" + level, condition) for level, condition in conditional_levels)
    return copts, conditional_copts


def _prepare_emission(target: CMakeTarget, pkg: str) -> _TargetEmission:
    """Gather the values needed to emit one target's CMake stanza."""
    hdrs = sorted(target.values["hdrs"])
    srcs, extracted_cond_srcs = _values_for_target(target, "srcs")
    copts, cond_copts = _values_for_target(target, "copts")
    includes, cond_includes = _values_for_target(target, "includes")
    defines, cond_defines = _values_for_target(target, "defines")
    local_defines, cond_local_defines = _values_for_target(target, "local_defines")
    # If a target has conditional sources but no fixed sources, it
    # must be created as a concrete (STATIC) library rather than
    # INTERFACE, so that target_sources(PRIVATE ...) works.
    has_concrete_sources = bool(srcs) or bool(extracted_cond_srcs)
    copts, cond_copts = _apply_native_speed_policy(
        target, copts, cond_copts, has_concrete_sources,
    )
    return _TargetEmission(
        target=target,
        pkg=pkg,
        cmake_name=cmake_target_name(pkg, target.name),
        bazel_label=target.label,
        kind=target.kind,
        hdrs=hdrs,
        srcs=srcs,
        extracted_cond_srcs=extracted_cond_srcs,
        copts=copts,
        cond_copts=cond_copts,
        includes=includes,
        cond_includes=cond_includes,
        defines=defines,
        cond_defines=cond_defines,
        local_defines=local_defines,
        cond_local_defines=cond_local_defines,
        condition=_condition_for_target(target),
        scope=_scope_for_target(target.kind, has_concrete_sources),
        option_scope=_compile_option_scope(target.kind, has_concrete_sources),
        include_scope=_include_scope(target.kind, has_concrete_sources),
        alwayslink=bool(target.values.get("alwayslink")) and has_concrete_sources,
    )


def _group_targets_by_package(
    targets: Dict[str, CMakeTarget],
) -> DefaultDict[str, List[CMakeTarget]]:
    """Group configured targets by package, dropping the umbrella and skips."""
    by_pkg: DefaultDict[str, List[CMakeTarget]] = DefaultDict(list)
    for label, target in targets.items():
        if label == "//:donner" or _is_skipped_package(target.package):
            continue
        if target.configs:
            by_pkg[target.package].append(target)
    return by_pkg


def _write_package_header(f) -> None:
    """Write the header comment and cmake_minimum_required for one package file."""
    f.write("##\n")
    f.write("## Generated by tools/cmake/gen_cmakelists.py - DO NOT EDIT\n")
    f.write("##\n\n")
    f.write("cmake_minimum_required(VERSION 3.20)\n\n")


def _handle_special_target(f, pkg: str, target: CMakeTarget) -> bool:
    """Emit or skip targets that need no library/binary stanza.

    Returns True when the target was fully handled: fuzzers and tests are
    skipped, embed_resources targets are emitted inline.
    """
    bazel_label = target.label
    kind = target.kind
    if "_fuzzer" in target.name:
        # Skip fuzzers, they are not built with CMake
        print(f"Skipping fuzzer {bazel_label}")
        return True
    if kind == "cc_test":
        # Tests are not part of the CMake mirror: the queried
        # deps(//:donner) closure cannot contain test-only leaves,
        # so a cc_test reaching this point is a query regression
        # that must not silently reintroduce an unexecuted test
        # set (issue #1212).
        print(f"Skipping test {bazel_label}: not in the CMake mirror")
        return True
    if kind == "packaged_resources":
        _emit_packaged_resources(f, target)
        return True
    if kind == "embed_resources":
        cmake_name = cmake_target_name(pkg, target.name)
        print(
            "Adding target:",
            cmake_name,
            f" (kind={kind})",
        )
        embed_info = get_embed_info(bazel_label)
        _emit_embed_resources(f, pkg, embed_info)
        return True
    return False


def _emit_library_target(f, e: _TargetEmission) -> None:
    """Emit a cc_library stanza: declaration, options, and includes."""
    if not e.srcs and e.extracted_cond_srcs:
        # Create concrete library with just headers; sources
        # will be added via target_sources() below.
        if e.alwayslink:
            f.write(f"add_library({e.cmake_name} OBJECT\n")
        else:
            f.write(f"add_library({e.cmake_name}\n")
        for path in e.hdrs:
            f.write(f"  {path}\n")
        f.write(")\n")
        if e.alwayslink:
            f.write(
                f"target_sources({e.cmake_name} INTERFACE $<TARGET_OBJECTS:{e.cmake_name}>)\n"
            )
        f.write(f"target_include_directories({e.cmake_name} PUBLIC ${{PROJECT_SOURCE_DIR}})\n")
        f.write(
            f"set_target_properties({e.cmake_name} PROPERTIES CXX_STANDARD 20 "
            "CXX_STANDARD_REQUIRED YES POSITION_INDEPENDENT_CODE YES)\n"
        )
        f.write(f"target_compile_options({e.cmake_name} PRIVATE -fno-exceptions)\n")
    else:
        write_library(f, e.cmake_name, e.srcs, e.hdrs, alwayslink=e.alwayslink)
    if e.copts:
        f.write(
            f"target_compile_options({e.cmake_name} {e.option_scope} {' '.join(e.copts)})\n"
        )
    for copt, copt_condition in e.cond_copts:
        _write_guarded_line(
            f,
            copt_condition,
            f"target_compile_options({e.cmake_name} {e.option_scope} {copt})\n",
        )
    if e.includes:
        for inc in e.includes:
            f.write(
                f"target_include_directories({e.cmake_name} {e.include_scope} "
                f'"${{PROJECT_SOURCE_DIR}}/{e.pkg}/{inc}")\n'
            )
    for inc, inc_condition in e.cond_includes:
        _write_guarded_line(
            f,
            inc_condition,
            f"target_include_directories({e.cmake_name} {e.include_scope} "
            f'"${{PROJECT_SOURCE_DIR}}/{e.pkg}/{inc}")\n',
        )


def _emit_binary_target(f, e: _TargetEmission) -> None:
    """Emit a cc_binary stanza: executable, options, and includes."""
    f.write(f"add_executable({e.cmake_name}\n")
    for p in e.srcs + e.hdrs:
        f.write(f"  {p}\n")
    f.write(")\n")
    f.write(
        f"target_include_directories({e.cmake_name} {e.scope} "
        "${PROJECT_SOURCE_DIR})\n"
    )
    f.write(
        f"set_target_properties({e.cmake_name} PROPERTIES "
        "CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES)\n"
    )
    flag = (
        "-fexceptions"
        if "_with_exceptions" in e.cmake_name
        else "-fno-exceptions"
    )
    all_copts = [flag] + e.copts
    f.write(
        f"target_compile_options({e.cmake_name} {e.scope} {' '.join(all_copts)})\n"
    )
    for copt, copt_condition in e.cond_copts:
        _write_guarded_line(
            f,
            copt_condition,
            f"target_compile_options({e.cmake_name} {e.scope} {copt})\n",
        )
    if e.includes:
        for inc in e.includes:
            f.write(
                f"target_include_directories({e.cmake_name} {e.scope} "
                f'"${{PROJECT_SOURCE_DIR}}/{e.pkg}/{inc}")\n'
            )
    for inc, inc_condition in e.cond_includes:
        _write_guarded_line(
            f,
            inc_condition,
            f"target_include_directories({e.cmake_name} {e.scope} "
            f'"${{PROJECT_SOURCE_DIR}}/{e.pkg}/{inc}")\n',
        )


def _emit_conditional_sources(f, e: _TargetEmission) -> None:
    """Emit conditional sources via target_sources()."""
    for cond_src, cond in e.extracted_cond_srcs:
        f.write(f"if({cond})\n")
        f.write(f"  target_sources({e.cmake_name} PRIVATE {cond_src})\n")
        f.write("endif()\n")


def _emit_target_defines(f, e: _TargetEmission) -> None:
    """Emit unconditional and conditional compile definitions."""
    # cc_test targets are skipped before emission, so only cc_binary takes
    # the executable scope here.
    define_scope = e.scope if e.kind == "cc_binary" else e.include_scope
    if e.defines:
        f.write(
            f"target_compile_definitions({e.cmake_name} {define_scope} "
            f"{' '.join(e.defines)})\n"
        )
    for define, define_condition in e.cond_defines:
        _write_guarded_line(
            f,
            define_condition,
            f"target_compile_definitions({e.cmake_name} {define_scope} {define})\n",
        )
    # Bazel `local_defines` reach only the target's own sources, which is CMake's PRIVATE scope.
    if e.option_scope != "PRIVATE":
        return
    if e.local_defines:
        f.write(
            f"target_compile_definitions({e.cmake_name} PRIVATE "
            f"{' '.join(e.local_defines)})\n"
        )
    for define, define_condition in e.cond_local_defines:
        _write_guarded_line(
            f,
            define_condition,
            f"target_compile_definitions({e.cmake_name} PRIVATE {define})\n",
        )


def _emit_package_target(
    f,
    pkg: str,
    target: CMakeTarget,
    targets_by_cmake_name: Dict[str, CMakeTarget],
) -> None:
    """Emit one target's full stanza: declaration, sources, defines, links."""
    e = _prepare_emission(target, pkg)
    if e.condition == "FALSE":
        print(f"Skipping target {e.bazel_label}: unsupported in CMake configs")
        return
    if e.condition:
        f.write(f"if({e.condition})\n")
    print(
        "Adding target:",
        e.cmake_name,
        f" (kind={e.kind}, srcs={len(e.srcs)}, hdrs={len(e.hdrs)})"
        + (f" [conditional: {e.condition}]" if e.condition else ""),
    )
    if e.kind == "cc_library":
        _emit_library_target(f, e)
    else:  # cc_binary (cc_test targets are skipped above)
        _emit_binary_target(f, e)
    _emit_conditional_sources(f, e)
    _emit_target_defines(f, e)
    _emit_links_and_system_includes(
        f,
        target,
        e.cmake_name,
        e.scope,
        targets_by_cmake_name,
    )
    _emit_threading_link(f, e.cmake_name, e.scope)
    if e.condition:
        f.write(f"endif() # {e.condition}\n")


def _emit_umbrella_dep(
    f,
    root_target: CMakeTarget,
    dep: str,
    configs: Set[str],
    targets_by_cmake_name: Dict[str, CMakeTarget],
) -> None:
    """Emit one umbrella link edge, honouring dep conditions."""
    resolution = _resolve_cmake_dep(dep)
    if resolution is None or resolution.kind != "target" or resolution.value == "donner":
        return
    condition = _condition_for_dep(
        root_target,
        resolution.value or dep,
        configs,
        targets_by_cmake_name,
    )
    if condition == "FALSE":
        return
    if condition is None:
        f.write(f"  target_link_libraries(donner INTERFACE {resolution.value})\n")
    else:
        f.write(f"  if({condition})\n")
        f.write(f"    target_link_libraries(donner INTERFACE {resolution.value})\n")
        f.write("  endif()\n")


def _emit_umbrella_target(
    targets: Dict[str, CMakeTarget],
    targets_by_cmake_name: Dict[str, CMakeTarget],
    output_dir: Path,
) -> None:
    """Append the umbrella INTERFACE target mirroring //:donner."""
    root = output_dir / "CMakeLists.txt"
    with root.open("a") as f:
        f.write("\n# Umbrella library for external consumers\n")
        f.write("if(NOT TARGET donner)\n")
        f.write("  add_library(donner INTERFACE)\n")
        root_target = targets.get("//:donner")
        if root_target is not None:
            for dep, configs in sorted(root_target.values["deps"].items()):
                _emit_umbrella_dep(f, root_target, dep, configs, targets_by_cmake_name)
        f.write("endif()\n")


def generate_all_packages(output_dir: Path = Path(".")) -> None:
    """Emit a CMakeLists.txt for every internal package discovered with Bazel."""

    print("Discovering configured cc_library and cc_binary targets...")
    targets = get_cmake_targets()
    targets_by_cmake_name = _targets_by_cmake_name(targets)
    by_pkg = _group_targets_by_package(targets)

    # Per-package generation
    for pkg, entries in by_pkg.items():
        cmake = output_dir / pkg / "CMakeLists.txt"
        cmake.parent.mkdir(parents=True, exist_ok=True)
        with cmake.open("w") as f:
            _write_package_header(f)
            for target in sorted(entries, key=lambda t: (t.kind, t.name)):
                if _handle_special_target(f, pkg, target):
                    continue
                _emit_package_target(f, pkg, target, targets_by_cmake_name)

    # Umbrella INTERFACE target mirroring //:donner
    _emit_umbrella_target(targets, targets_by_cmake_name, output_dir)

#
# Entry point
#


def _collect_cmake_files(root: Path) -> List[Path]:
    """Collect all CMakeLists.txt files under *root* (relative paths)."""
    return sorted(p.relative_to(root) for p in root.rglob("CMakeLists.txt"))


# Known targets that are provided by FetchContent, find_package, or hand-written
# parts of the generator (i.e., not defined by add_library in per-package files).
# The validator accepts references to these targets without flagging them.
_KNOWN_EXTERNAL_TARGETS: Set[str] = {
    # FetchContent
    "EnTT::EnTT",
    "gmock", "gmock_main", "gtest", "gtest_main",
    "nlohmann_json::nlohmann_json",
    "pixelmatch-cpp17",
    "zlib", "zlibstatic",
    "SheenBidi",
    "rules_cc_runfiles",
    # Abseil (pattern: absl::*)
    # Skia/tiny-skia backends
    "skia", "tiny_skia",
    # STB hand-written targets
    "stb_image", "stb_image_write", "stb_truetype",
    # Brotli / WOFF2
    "brotlidec", "brotlienc", "woff2dec",
    # System libraries
    "${FREETYPE_LIBRARIES}", "${HARFBUZZ_LIBRARIES}",
    "${FONTCONFIG_LIBRARIES}",
    "Threads::Threads",
    # Fallback umbrella
    "donner",
}


def _extract_cmake_targets_and_refs(
    root: Path,
    allowed_files: Optional[Set[Path]] = None,
) -> Tuple[Set[str], Dict[str, List[Tuple[str, Path]]], Dict[str, List[Tuple[str, Path]]]]:
    """Parse all CMakeLists.txt files under *root* and extract:
    - defined_targets: set of target names defined via add_library/add_executable
    - linked_targets: dict of target -> list of (referenced_target, file_path) from target_link_libraries
    - source_refs: dict of target -> list of (source_file, cmake_file_path) from add_library/add_executable/target_sources
    """
    defined: Set[str] = set()
    linked: Dict[str, List[Tuple[str, Path]]] = {}
    sources: Dict[str, List[Tuple[str, Path]]] = {}

    # Patterns to match CMake commands. Intentionally conservative.
    add_lib_re = re.compile(
        r"add_(?:library|executable)\s*\(\s*([A-Za-z0-9_:-]+)(?:\s+(?:STATIC|SHARED|MODULE|INTERFACE|OBJECT))?\s*([^)]*)\)",
        re.DOTALL,
    )
    tgt_sources_re = re.compile(
        r"target_sources\s*\(\s*([A-Za-z0-9_:-]+)\s+(?:PRIVATE|PUBLIC|INTERFACE)\s+([^)]*)\)",
        re.DOTALL,
    )
    tgt_link_re = re.compile(
        r"target_link_libraries\s*\(\s*([A-Za-z0-9_:-]+)\s+(?:PRIVATE|PUBLIC|INTERFACE|LINK_PUBLIC|LINK_PRIVATE)\s+([^)]*)\)",
        re.DOTALL,
    )

    for cmake_file in root.rglob("CMakeLists.txt"):
        if allowed_files is not None:
            if cmake_file.relative_to(root) not in allowed_files:
                continue
        text = cmake_file.read_text()

        # Strip comment lines so they don't interfere with regex matching.
        text = re.sub(r"#[^\n]*", "", text)

        for m in add_lib_re.finditer(text):
            name = m.group(1)
            defined.add(name)
            body = m.group(2).strip()
            srcs_list = sources.setdefault(name, [])
            for tok in body.split():
                tok = tok.strip()
                if not tok:
                    continue
                # Skip CMake keywords
                if tok in ("INTERFACE", "STATIC", "SHARED", "OBJECT", "PUBLIC", "PRIVATE"):
                    continue
                # Skip generator expressions and variable refs
                if tok.startswith("$") or tok.startswith("${"):
                    continue
                srcs_list.append((tok, cmake_file))

        for m in tgt_sources_re.finditer(text):
            name = m.group(1)
            body = m.group(2).strip()
            srcs_list = sources.setdefault(name, [])
            for tok in body.split():
                tok = tok.strip()
                if not tok or tok.startswith("$"):
                    continue
                srcs_list.append((tok, cmake_file))

        for m in tgt_link_re.finditer(text):
            name = m.group(1)
            body = m.group(2).strip()
            refs = linked.setdefault(name, [])
            for tok in body.split():
                tok = tok.strip()
                if not tok or tok.startswith("$"):
                    continue
                refs.append((tok, cmake_file))

    return defined, linked, sources


def _rust_toolchain_errors(gen_root: Path, generated_files: Set[Path]) -> List[str]:
    """Errors for emitted CMake that would reach a Rust toolchain.

    Donner's build contains no Rust compiler invocation, no Rust package-manager
    execution, and no Rust-built library. The repository-wide scan covers tracked
    files; these files are generated and git-ignored, so this is the only place
    they can be read. The token list is shared with that scan rather than
    restated here, which also keeps this file clear of the words it looks for:
    the same scan reads this source, and it does not exempt comments, because a
    string that reaches the emitted output is indistinguishable from prose to a
    lexical check.
    """
    errors: List[str] = []
    for rel in sorted(generated_files):
        try:
            text = (gen_root / rel).read_text(encoding="utf-8").lower()
        except (OSError, UnicodeDecodeError):
            continue
        found = sorted(token for token in CMAKE_RUST_TOKENS if token in text)
        if found:
            errors.append(f"{rel}: emitted CMake invokes a Rust toolchain: {', '.join(found)}")
    return errors


def _install_surface_errors(gen_root: Path, generated_files: Set[Path]) -> List[str]:
    """Reject install rules until generated install artifacts have their own scanner."""
    errors: List[str] = []
    install_re = re.compile(r"^\s*install\s*\(", re.IGNORECASE | re.MULTILINE)
    for rel in sorted(generated_files):
        try:
            text = (gen_root / rel).read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError):
            continue
        if install_re.search(text):
            errors.append(
                f"{rel}: emitted CMake adds an install rule before install artifacts are scanned"
            )
    return errors


def _validate_generated_output(gen_root: Path, workspace: Path, generated_files: Set[Path]) -> List[str]:
    """Statically validate the generated CMakeLists.txt files.

    Only the files in *generated_files* (relative paths) are validated - this
    excludes vendored/untouched third-party CMakeLists.txt files.

    Checks:
    - Every source file referenced in add_library/add_executable/target_sources exists.
    - Every target referenced in target_link_libraries is either defined or known external.
    - No emitted file invokes a Rust toolchain.
    - No install surface exists before generated install artifacts have a scanner.

    Returns a list of human-readable error messages. Empty = valid.
    """
    errors: List[str] = _rust_toolchain_errors(gen_root, generated_files)
    errors.extend(_install_surface_errors(gen_root, generated_files))
    defined, linked, sources = _extract_cmake_targets_and_refs(gen_root, allowed_files=generated_files)

    # Combine defined targets with known external targets for linkage validation.
    all_targets = defined | _KNOWN_EXTERNAL_TARGETS

    # 1. Check source files exist (resolved relative to the CMakeLists.txt file's directory)
    for target, refs in sources.items():
        for src_ref, cmake_file in refs:
            # Source files are relative to the containing CMakeLists.txt's dir
            # but resolved against the source workspace, even when the generated files are staged.
            cmake_dir_rel = cmake_file.parent.relative_to(gen_root)
            # For the root CMakeLists.txt, sources are relative to workspace root.
            candidate = workspace / cmake_dir_rel / src_ref
            if not candidate.exists():
                errors.append(
                    f"{cmake_file.relative_to(gen_root)}: target '{target}' "
                    f"references missing source '{src_ref}' (expected at {candidate})"
                )

    # 2. Check linked targets are defined
    for target, refs in linked.items():
        for ref_target, cmake_file in refs:
            # Allow absl::* pattern and anything matching known externals
            if ref_target.startswith("absl::"):
                continue
            if ref_target in all_targets:
                continue
            errors.append(
                f"{cmake_file.relative_to(gen_root)}: target '{target}' links "
                f"against undefined target '{ref_target}'"
            )

    return errors


def _format_command_error(prefix: str, command: List[str], output: str) -> str:
    """Format a subprocess failure for human-readable diagnostics."""
    rendered_output = output.strip() if output.strip() else "(no output captured)"
    return f"{prefix}\n  {' '.join(command)}\n\n{rendered_output}"


def _cmake_build_parallel_jobs(jobs: Optional[int]) -> Optional[int]:
    """Honor CMake's concurrency environment unless explicit jobs were supplied."""
    if jobs is not None:
        return max(1, jobs or os.cpu_count() or 1)
    configured = os.environ.get("CMAKE_BUILD_PARALLEL_LEVEL")
    if configured is None:
        return max(1, os.cpu_count() or 1)
    if configured == "":
        return None
    parallel_jobs = int(configured)
    if parallel_jobs <= 0:
        raise ValueError("CMAKE_BUILD_PARALLEL_LEVEL must be a positive integer")
    return parallel_jobs


def _run_cmake_build_validation(
    source_dir: Path,
    build_dir: Path,
    *,
    jobs: Optional[int] = None,
) -> Optional[str]:
    """Configure and build a generated CMake tree.

    Returns ``None`` on success, or a human-readable error string on failure.
    """
    try:
        parallel_jobs = _cmake_build_parallel_jobs(jobs)
    except ValueError as error:
        return f"Invalid CMake build concurrency: {error}"

    configure_cmd = ["cmake", "-S", ".", "-B", str(build_dir)]
    try:
        configure_result = subprocess.run(
            configure_cmd,
            cwd=source_dir,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            check=False,
        )
    except FileNotFoundError:
        return (
            "CMake configure failed:\n"
            f"  {' '.join(configure_cmd)}\n\n"
            "cmake command not found. Install cmake to use --build validation."
        )
    if configure_result.returncode != 0:
        return _format_command_error(
            "CMake configure failed:",
            configure_cmd,
            configure_result.stdout,
        )

    build_cmd = ["cmake", "--build", str(build_dir), "--parallel"]
    if parallel_jobs is not None:
        build_cmd.append(str(parallel_jobs))
    try:
        build_result = subprocess.run(
            build_cmd,
            cwd=source_dir,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            check=False,
        )
    except FileNotFoundError:
        return (
            "CMake build failed:\n"
            f"  {' '.join(build_cmd)}\n\n"
            "cmake command not found. Install cmake to use --build validation."
        )
    if build_result.returncode != 0:
        return _format_command_error(
            "CMake build failed:",
            build_cmd,
            build_result.stdout,
        )

    return None


@contextmanager
def _generation_lock(destination: Path):
    """Serialize CMakeLists writers for this output tree, including deep-check rollback."""
    # Keep a stable lock inode. Closing the descriptor releases the OS lock even
    # if the writer exits unexpectedly; removing the file would split waiters.
    with (destination / ".donner-cmake.lock").open("a+b") as handle:
        if os.name == "nt":
            import errno
            import msvcrt
            handle.seek(0)
            while True:
                try:
                    msvcrt.locking(handle.fileno(), msvcrt.LK_LOCK, 1)
                    break
                except OSError as error:
                    # LK_LOCK retries for a bounded interval. A deep check may
                    # be compiling longer than that interval.
                    if error.errno not in (errno.EACCES, errno.EDEADLK):
                        raise
        else:
            import fcntl
            fcntl.flock(handle.fileno(), fcntl.LOCK_EX)
        yield


def _install_checked_files(
    workspace: Path, staged: Path, generated: Set[Path], backup: Path, restore: ExitStack,
) -> None:
    """Install exactly the validated files, keeping rollback state for each completed replacement."""
    for rel in sorted(generated):
        dest = workspace / rel
        original = backup / rel
        had_original = dest.is_symlink() or dest.is_file()
        if had_original:
            original.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(dest, original, follow_symlinks=False)
        elif dest.exists():
            raise ValueError(f"Generated file destination is not a file: {dest}")
        (staged / rel).replace(dest)
        if had_original:
            restore.callback(original.replace, dest)
        else:
            restore.callback(dest.unlink, missing_ok=True)


def _parse_generation_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Generate CMakeLists.txt files for Donner from Bazel targets."
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help=("Generate CMakeLists.txt files and statically validate the output. "
              "Exits 1 if any referenced source is missing, any target is undefined, "
              "or any external dep is unmapped. By default, leaves the workspace unchanged."),
    )
    parser.add_argument(
        "--keep-generated",
        action="store_true",
        help="With --check, leave the successfully validated CMakeLists.txt files for a consumer build.",
    )
    parser.add_argument(
        "--build",
        action="store_true",
        help=("With --check, also run 'cmake -S . -B <temp build dir>' followed by "
              "'cmake --build' on the generated tree. This is slower than the "
              "default static validation and is intended as an opt-in deep check."),
    )
    parser.add_argument(
        "--output-dir",
        type=Path,
        default=None,
        help="Write generated files to this directory instead of the workspace.",
    )
    parser.add_argument(
        "--bazel-startup-arg",
        action="append",
        default=[],
        help=("Pass a startup argument to Bazel before cquery. May be specified "
              "more than once, for example --bazel-startup-arg=--host_jvm_args=-Xmx4g."),
    )
    args = parser.parse_args()
    if args.build and not args.check:
        parser.error("--build requires --check")
    if args.keep_generated and (not args.check or args.output_dir):
        parser.error("--keep-generated requires --check in the workspace")
    return args


def _use_checked_output(workspace, scratch, staged, generated, args):
    """Keep or temporarily build the validated files under the workspace writer lock."""
    build_error = None
    with _generation_lock(workspace), ExitStack() as restore:
        _install_checked_files(workspace, staged, generated, scratch / "original", restore)
        if args.build:
            print("Static validation passed; configuring and building generated tree...")
            with tempfile.TemporaryDirectory(prefix="donner-cmake-build-") as build_dir:
                build_error = _run_cmake_build_validation(workspace, Path(build_dir) / "build")
        if args.keep_generated and not build_error:
            restore.pop_all()

    return build_error


def _generate_checked(args):
    workspace = Path.cwd()
    build_error: Optional[str] = None
    print("Generating and validating CMakeLists.txt files...")
    install = args.keep_generated or args.build
    with tempfile.TemporaryDirectory(prefix=".donner-cmake-check-",
                                     dir=workspace if install else None) as temp:
        scratch = Path(temp)
        staged = scratch / "generated"
        staged.mkdir()
        generate_root(staged)
        generate_all_packages(staged)
        generated = set(_collect_cmake_files(staged))
        errors = _validate_generated_output(staged, workspace, generated)
        if not errors and not _unmapped_deps and install:
            build_error = _use_checked_output(workspace, scratch, staged, generated, args)
    return errors, build_error


def _report_validation(errors, build_error, build):
    had_errors = bool(errors) or bool(_unmapped_deps) or build_error is not None
    if errors:
        print(f"\n{'='*60}")
        print(f"CMakeLists.txt VALIDATION FAILED ({len(errors)} error(s))")
        print(f"{'='*60}")
        for e in errors:
            print(f"  {e}")
    if build_error:
        print(f"\n{'='*60}")
        print("CMakeLists.txt BUILD VALIDATION FAILED")
        print(f"{'='*60}")
        print(build_error)
    if _unmapped_deps:
        print(f"\nUnmapped external dependencies ({len(_unmapped_deps)}):")
        for msg in _unmapped_deps:
            print(f"  {msg}")
        print(
            "\nAdd these to tools/cmake/external_deps.json as a target, "
            "system dependency, or ignored dependency with a reason."
        )

    if had_errors:
        sys.exit(1)
    if build:
        print("CMakeLists.txt validation and build passed.")
    else:
        print("CMakeLists.txt validation passed.")
    sys.exit(0)


def _generate_unchecked(output_dir):
    if output_dir:
        output_dir.mkdir(parents=True, exist_ok=True)
        os.chdir(output_dir)

    print("Generating CMakeLists.txt files for Donner libraries...")
    print("This may take a while, please wait...\n")

    with _generation_lock(Path.cwd()):
        generate_root()
        generate_all_packages()

    if _unmapped_deps:
        print("\nWARNING: Unmapped external dependencies:")
        for msg in _unmapped_deps:
            print(f"  {msg}")

    print("\nCMakeLists.txt generation complete.")
    print("You can now build Donner with CMake as follows:")
    print("  cmake -S . -B build && cmake --build build -j$(nproc)")
    print("\nOptions:")
    print("  -DDONNER_RENDERER_BACKEND=tiny_skia  (default)")
    print("  -DDONNER_TEXT=OFF                     Disable text rendering")
    print("  -DDONNER_TEXT_FULL=ON                 Enable FreeType + HarfBuzz shaping")
    print("  -DDONNER_TEXT_WOFF2=OFF               Disable WOFF2 support")
    print("  -DDONNER_FILTERS=OFF                  Disable filter effects")
    print("  -DDONNER_THREADING=OFF                Compile threading out of the task scheduler")




def main() -> None:
    """Generate the CMake build and optionally validate or retain it."""
    args = _parse_generation_args()
    _set_bazel_startup_args(args.bazel_startup_arg)
    if args.check:
        errors, build_error = _generate_checked(args)
        _report_validation(errors, build_error, args.build)
    else:
        _generate_unchecked(args.output_dir)


if __name__ == "__main__":
    main()
