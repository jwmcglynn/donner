#!/usr/bin/env python3
"""Retain an ad-hoc-signed macOS editor ZIP before release-candidate assembly."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import stat
import struct
import subprocess
import tempfile
import zipfile

from tools import bcr_source, native_producer, release_cli


SCHEMA = 2
INPUTS = (*release_cli.INPUTS, "donner/editor/art/Info.plist", "tools/ci_macos_xcode.txt",
          "build_defs/editor_build_info.bzl", "build_defs/BUILD.bazel",
          "donner/editor/write_build_info.sh")
ARCHIVE = "donner-editor_darwin_arm64.zip"
NAMES = (ARCHIVE, ARCHIVE + ".sha256", ARCHIVE + ".provenance",
         ARCHIVE + ".bazel.lock", ARCHIVE + ".NOTICE.txt")
MAX_ARCHIVE_BYTES = 512 * 1024 * 1024
MAX_MEMBER_BYTES = 256 * 1024 * 1024
MAX_TOTAL_BYTES = 1024 * 1024 * 1024
MAX_FILES = 2048
MAX_CONTROL_BYTES = 1024 * 1024
BUNDLE = "Donner SVG Editor.app"
RESOURCE_ROOT = BUNDLE + "/Contents/Resources/donner-assets/"
RESOURCE_MANIFEST = RESOURCE_ROOT + "manifest.json"
REQUIRED = {"LICENSE", "NOTICE.txt", RESOURCE_MANIFEST, "Donner SVG Editor.app/Contents/Info.plist",
            "Donner SVG Editor.app/Contents/MacOS/Donner", "Donner SVG Editor.app/Contents/Resources/Donner.icns",
            "Donner SVG Editor.app/Contents/_CodeSignature/CodeResources"}
NATIVE_CHECKS = {"architecture": "arm64", "signature": "ad-hoc",
                 "dependency_closure": "bundle-and-system", "zip_roundtrip": True,
                 "entrypoint": "invalid-option-exit-before-window"}


def _safe_name(name: str) -> None:
    if name in {"LICENSE", "NOTICE.txt"}:
        return
    if not name.startswith(BUNDLE + "/"):
        raise ValueError("native editor ZIP has an unsafe or unexpected path")
    if any(part.casefold().endswith((".dsym", ".debug", ".dwo", ".pdb"))
           or part.casefold() in ("delivery.json", "custody.json") for part in name.split("/")):
        raise ValueError("native editor ZIP must not contain diagnostic companions")
    relative = name[len(BUNDLE) + 1:]
    path = PurePosixPath(relative)
    if (not relative or len(name) > 256 or not re.fullmatch(r"[A-Za-z0-9._/-]+", relative)
            or path.is_absolute() or any(part in ("", ".", "..") for part in relative.split("/"))):
        raise ValueError("native editor ZIP has an unsafe or unexpected path")


def _checked_info(item: zipfile.ZipInfo) -> int:
    _safe_name(item.filename)
    mode = item.external_attr >> 16
    if (item.is_dir() or stat.S_IFMT(mode) != stat.S_IFREG
            or stat.S_IMODE(mode) not in (0o644, 0o755) or item.flag_bits & 1
            or item.compress_type not in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED)
            or item.extra or item.comment or not 0 < item.file_size <= MAX_MEMBER_BYTES):
        raise ValueError("native editor ZIP has an unsupported entry or size")
    return stat.S_IMODE(mode)


def _check_zip_directory(path: Path) -> None:
    with path.open("rb") as stream:
        if stream.read(4) != b"PK\x03\x04":
            raise ValueError("native editor ZIP has an invalid local header")
        stream.seek(-22, 2)
        end = stream.read(22)
    fields = struct.unpack("<4s4H2IH", end)
    marker, disk, directory_disk, disk_count, count, size, offset, comment = fields
    if (marker != b"PK\x05\x06" or disk or directory_disk or disk_count != count
            or not 0 < count <= MAX_FILES or comment or size > MAX_FILES * 1024
            or offset + size != path.stat().st_size - 22):
        raise ValueError("native editor ZIP central directory exceeds its bounded contract")


def _check_prefix_case(name: str, prefixes: dict) -> None:
    parts = name.split("/")
    for index in range(1, len(parts) + 1):
        prefix = "/".join(parts[:index])
        prior = prefixes.setdefault(prefix.casefold(), prefix)
        if prior != prefix:
            raise ValueError("native editor ZIP has case-colliding directories")


def _admit_members(archive: zipfile.ZipFile, required: set[str]) -> dict:
    files, prefixes = {}, {}
    folded = set()
    total = 0
    entries = archive.infolist()
    if not 0 < len(entries) <= MAX_FILES:
        raise ValueError("native editor ZIP has too many entries")
    for item in entries:
        mode = _checked_info(item)
        if item.filename.casefold() in folded:
            raise ValueError("native editor ZIP has duplicate or case-colliding entries")
        folded.add(item.filename.casefold())
        _check_prefix_case(item.filename, prefixes)
        total += item.file_size
        if total > MAX_TOTAL_BYTES:
            raise ValueError("native editor ZIP exceeds its expanded size limit")
        files[item.filename] = {"mode": mode, "size": item.file_size}
    if not required <= files.keys():
        raise ValueError("native editor ZIP is missing required app or license files")
    for name in files:
        if any(str(parent).casefold() in folded for parent in PurePosixPath(name).parents):
            raise ValueError("native editor ZIP has conflicting file and directory paths")
    return files


def _member_digest(archive: zipfile.ZipFile, name: str, size: int) -> str:
    with archive.open(name) as stream:
        checksum = hashlib.sha256()
        count = 0
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            count += len(chunk)
            if count > size:
                raise ValueError("native editor ZIP member exceeds its declared size")
            checksum.update(chunk)
    if count != size:
        raise ValueError("native editor ZIP member differs from its declared size")
    return checksum.hexdigest()


def _check_resources(archive: zipfile.ZipFile, files: dict) -> None:
    resources = {name: record for name, record in files.items() if name.startswith(RESOURCE_ROOT)}
    if (sum(record["size"] for record in resources.values()) > release_cli.MAX_PACKAGE_BYTES
            or any(record["size"] > release_cli.MAX_RESOURCE_BYTES for record in resources.values())
            or files[RESOURCE_MANIFEST]["size"] > release_cli.MAX_MANIFEST_BYTES):
        raise ValueError("native editor resources exceed their byte budget")
    release_cli._validate_resources({
        "donner-assets/" + name.removeprefix(RESOURCE_ROOT): archive.read(name)
        for name in resources})
    if not json.loads(archive.read(RESOURCE_MANIFEST))["assets"]:
        raise ValueError("native editor resource manifest must not be empty")


def inspect_archive(path: Path, *, external_resources: bool = True) -> dict:
    """Validate bounded ZIP contents and return each retained file's digest and mode.

    v0.8 editors embed their resources in the executable. `external_resources=False` selects that
    layout, which must then have no external resource at all.
    """
    if path.is_symlink() or not path.is_file() or not 22 <= path.stat().st_size <= MAX_ARCHIVE_BYTES:
        raise ValueError("native editor ZIP is missing, linked, empty or too large")
    _check_zip_directory(path)
    with zipfile.ZipFile(path) as archive:
        files = _admit_members(
            archive, REQUIRED if external_resources else REQUIRED - {RESOURCE_MANIFEST})
        for name, record in files.items():
            record["sha256"] = _member_digest(archive, name, record["size"])
        if files["Donner SVG Editor.app/Contents/MacOS/Donner"]["mode"] != 0o755:
            raise ValueError("native editor executable has lost its executable mode")
        if external_resources:
            _check_resources(archive, files)
        elif any(name.startswith(RESOURCE_ROOT) for name in files):
            raise ValueError("native editor ZIP has unexpected external resources")
        if files["Donner SVG Editor.app/Contents/Info.plist"]["size"] > MAX_CONTROL_BYTES:
            raise ValueError("native editor Info.plist is too large")
    return files


def _input_digests(root: Path) -> dict:
    return {name: release_cli.digest(root / name) for name in INPUTS}


def _check_app_metadata(root: Path, files: dict) -> None:
    expected = release_cli.digest(root / "donner/editor/art/Info.plist")
    if files["Donner SVG Editor.app/Contents/Info.plist"]["sha256"] != expected:
        raise ValueError("native editor Info.plist differs from the committed source")


def _tool_failure(args: tuple[str, ...], output, failure) -> str:
    output.seek(0)
    diagnostic = output.read(MAX_CONTROL_BYTES).lower()
    reasons = {
        b"a sealed resource is missing or invalid": "sealed-resource-invalid",
        b"code object is not signed at all": "unsigned-code",
        b"invalid signature": "invalid-signature",
        b"unsealed contents present": "unsealed-content",
        b"operation not permitted": "operation-not-permitted",
        b"permission denied": "permission-denied",
        b"resource fork, finder information": "unsupported-file-metadata",
        b"bundle format unrecognized": "unrecognized-bundle",
        b"too many levels of symbolic links": "symlink-resolution-failed",
    }
    reason = next((label for text, label in reasons.items() if text in diagnostic), "unclassified")
    program = {"/usr/bin/codesign": "codesign", "/usr/bin/otool": "otool",
               "/usr/bin/lipo": "lipo"}.get(args[0], "platform-tool")
    status = str(failure.returncode) if isinstance(failure, subprocess.CalledProcessError) else "unavailable"
    return "native editor platform validation failed: " + program + ": " + reason + ": exit=" + status


def _tool(*args: str) -> str:
    with tempfile.TemporaryFile() as output:
        try:
            subprocess.run(args, check=True, stdout=output, stderr=subprocess.STDOUT, timeout=60)
        except (OSError, subprocess.SubprocessError) as failure:
            raise ValueError(_tool_failure(args, output, failure)) from None
        if output.tell() > MAX_CONTROL_BYTES:
            raise ValueError("native editor platform validation output is too large")
        output.seek(0)
        return output.read().decode("utf-8")


def _expanded_path(value: str, image: Path, app: Path) -> Path:
    value = value.replace("@executable_path", str(app / "Contents/MacOS"))
    value = value.replace("@loader_path", str(image.parent))
    path = Path(value)
    resolved = path.resolve()
    code_roots = [app.resolve() / "Contents/MacOS", app.resolve() / "Contents/Frameworks"]
    if not path.is_absolute() or not any(resolved.is_relative_to(root) for root in code_roots):
        raise ValueError("native editor dependency escapes the application bundle")
    return resolved


def _rpaths(image: Path, app: Path) -> list[Path]:
    paths = []
    in_rpath = False
    for line in _tool("/usr/bin/otool", "-l", str(image)).splitlines():
        stripped = line.strip()
        if stripped.startswith("cmd "):
            in_rpath = stripped == "cmd LC_RPATH"
        if in_rpath and stripped.startswith("path "):
            paths.append(_expanded_path(stripped[5:].split(" (offset ")[0], image, app))
    return paths


def _check_dependency(dependency: str, image: Path, app: Path, paths: list[Path],
                      validated: set[Path]) -> None:
    if dependency.startswith(("/System/Library/", "/usr/lib/")):
        if ".." in PurePosixPath(dependency).parts:
            raise ValueError("native editor system dependency has a noncanonical path")
        return
    if dependency.startswith("@rpath/"):
        matches = [_expanded_path(str(base / dependency[7:]), image, app) for base in paths]
    else:
        matches = [_expanded_path(dependency, image, app)]
    if not any(path in validated and path.is_file() for path in matches):
        raise ValueError("native editor dependency is outside the validated image inventory")


def _check_dependencies(image: Path, app: Path, main_rpaths: list[Path],
                        validated: set[Path]) -> None:
    paths = _rpaths(image, app) + main_rpaths
    for line in _tool("/usr/bin/otool", "-L", str(image)).splitlines()[1:]:
        dependency = line.strip().split(" (compatibility version ")[0]
        _check_dependency(dependency, image, app, paths, validated)


def validate_native(app: Path) -> None:
    """Check the existing bundle's signatures, arm64 images and local dependency closure on macOS."""
    app = app.resolve()
    executable = app / "Contents/MacOS/Donner"
    _tool("/usr/bin/codesign", "--verify", "--deep", "--strict", str(app))
    signature = _tool("/usr/bin/codesign", "--display", "--verbose=4", str(app))
    if "Signature=adhoc" not in signature:
        raise ValueError("native editor signing identity differs from the ad-hoc contract")
    images = [executable, *sorted((app / "Contents/Frameworks").glob("*.dylib"))]
    main_rpaths = _rpaths(executable, app)
    validated = {image.resolve() for image in images}
    for image in images:
        if _tool("/usr/bin/lipo", "-archs", str(image)).strip() != "arm64":
            raise ValueError("native editor image is not arm64")
        _check_dependencies(image, app, main_rpaths, validated)


def _regular_size(path: Path) -> int:
    if path.is_symlink() or not path.is_file() or not 0 < path.stat().st_size <= MAX_MEMBER_BYTES:
        raise ValueError("native editor bundle has an invalid or linked file")
    return path.stat().st_size


def _bundle_files(app: Path, license_path: Path, notice: Path) -> list:
    files = [("LICENSE", license_path), ("NOTICE.txt", notice)]
    if app.is_symlink() or not app.is_dir():
        raise ValueError("native editor bundle is missing or linked")
    visited = 0
    total = _regular_size(license_path) + _regular_size(notice)
    for parent, directories, names in os.walk(app, followlinks=False):
        visited += 1 + len(names) + len(directories)
        if visited > MAX_FILES:
            raise ValueError("native editor bundle has too many entries")
        if any((Path(parent) / name).is_symlink() for name in directories):
            raise ValueError("native editor bundle contains a symlink")
        for name in names:
            path = Path(parent) / name
            total += _regular_size(path)
            if total > MAX_TOTAL_BYTES:
                raise ValueError("native editor bundle exceeds its expanded size limit")
            files.append((BUNDLE + "/" + str(path.relative_to(app)), path))
    return files


def _write_zip(app: Path, license_path: Path, notice: Path, output: Path) -> None:
    files = _bundle_files(app, license_path, notice)
    with zipfile.ZipFile(output, "x", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for name, source in sorted(files):
            _safe_name(name)
            info = zipfile.ZipInfo(name, (1980, 1, 1, 0, 0, 0))
            info.create_system = 3
            mode = 0o755 if source.stat().st_mode & 0o111 else 0o644
            info.external_attr = (stat.S_IFREG | mode) << 16
            info.compress_type = zipfile.ZIP_DEFLATED
            with source.open("rb") as reader, archive.open(info, "w") as writer:
                shutil.copyfileobj(reader, writer, length=1024 * 1024)


def _expected_build_info(root: Path, commit: str) -> bytes:
    if not isinstance(commit, str) or not release_cli.COMMIT.fullmatch(commit):
        raise ValueError("native editor build identity requires a full source commit")
    version = bcr_source.module_values((root / "MODULE.bazel").read_text())["version"]
    return f"{version}\n{commit}\n".encode("ascii")


def check_build_info(root: Path, build_info: Path, commit: str) -> str:
    """Require generated build identity to equal the selected source version and full commit."""
    expected = _expected_build_info(root, commit)
    if (build_info.is_symlink() or not build_info.is_file() or build_info.stat().st_size > 1024
            or build_info.read_bytes() != expected):
        raise ValueError("native editor build identity differs from the selected source")
    return hashlib.sha256(expected).hexdigest()


def _check_embedded_build_info(archive: Path, expected: bytes) -> None:
    tail = b""
    with zipfile.ZipFile(archive) as package:
        with package.open(BUNDLE + "/Contents/MacOS/Donner") as executable:
            for chunk in iter(lambda: executable.read(1024 * 1024), b""):
                data = tail + chunk
                if expected in data:
                    return
                tail = data[-len(expected):]
    raise ValueError("native editor executable does not contain the selected build identity")


def create_validated_archive(root: Path, app: Path, notice: Path, output: Path,
                             commit: str) -> dict:
    """Validate actual app bytes, preserve signatures through ZIP rename, and check source identity."""
    release_cli._check_notice(notice)
    validate_native(app)
    _write_zip(app, root / "LICENSE", notice, output)
    files = inspect_archive(output)
    _check_app_metadata(root, files)
    _check_embedded_build_info(output, _expected_build_info(root, commit))
    _roundtrip(output, files)
    return files


def _roundtrip(path: Path, files: dict) -> None:
    with tempfile.TemporaryDirectory(prefix="donner-editor-verify-") as temporary:
        root = Path(temporary)
        with zipfile.ZipFile(path) as archive:
            for name, record in files.items():
                destination = root / name
                destination.parent.mkdir(parents=True, exist_ok=True)
                with archive.open(name) as reader, destination.open("xb") as writer:
                    shutil.copyfileobj(reader, writer, length=1024 * 1024)
                destination.chmod(record["mode"])
        validate_native(root / BUNDLE)
        _check_entrypoint(root / BUNDLE)


def _check_entrypoint(app: Path, environment: dict | None = None) -> None:
    option = "--donner-release-loader-check"
    environment = {key: value for key, value in (os.environ if environment is None else environment).items()
                   if not key.startswith(("DYLD_", "RUNFILES_"))
                   and key not in {"BUILD_WORKING_DIRECTORY", "BUILD_WORKSPACE_DIRECTORY",
                                   "LD_LIBRARY_PATH", "JAVA_RUNFILES", "PYTHON_RUNFILES"}}
    with tempfile.TemporaryFile() as output:
        try:
            result = subprocess.run([str(app / "Contents/MacOS/Donner"), option],
                                    stdout=subprocess.DEVNULL, stderr=output, timeout=30,
                                    cwd=app.parent, env=environment)
        except (OSError, subprocess.SubprocessError):
            raise ValueError("native editor extracted entrypoint could not run") from None
        if output.tell() > MAX_CONTROL_BYTES:
            raise ValueError("native editor entrypoint output is too large")
        output.seek(0)
        expected = ("Unknown option " + option + "\nUsage: donner-editor ").encode()
        if result.returncode != 1 or not output.read(len(expected)).startswith(expected):
            raise ValueError("native editor extracted entrypoint did not reject the test option")


def _approved_xcodes(root: Path) -> list[str]:
    rows = [line for line in (root / "tools/ci_macos_xcode.txt").read_text().splitlines()
            if line.strip() and not line.lstrip().startswith("#")]
    if (not 1 <= len(rows) <= 2
            or any(not re.fullmatch(r"[0-9]+\.[0-9]+(?:\.[0-9]+)? [0-9]+[A-Z][0-9]+[a-z]?", row)
                   for row in rows)
            or len({row.split()[0] for row in rows}) != len(rows)):
        raise ValueError("native editor Xcode policy is invalid")
    return rows


def _native_toolchain(root: Path) -> dict:
    approved = _approved_xcodes(root)
    xcode = _tool("/usr/bin/xcodebuild", "-version").strip().splitlines()
    actual = next((row for row in approved
                   if xcode == ["Xcode " + row.split()[0], "Build version " + row.split()[1]]), None)
    if actual is None:
        raise ValueError("native editor Xcode differs from the source policy")
    sdk = _tool("/usr/bin/xcrun", "--sdk", "macosx", "--show-sdk-version").strip()
    if not re.fullmatch(r"[0-9]+(?:\.[0-9]+){1,2}", sdk):
        raise ValueError("native editor SDK version is invalid")
    return {"xcode": actual, "macos_sdk": sdk}


def _check_toolchain(root: Path, value: object) -> None:
    approved = _approved_xcodes(root)
    if (not isinstance(value, dict) or set(value) != {"xcode", "macos_sdk"}
            or value["xcode"] not in approved
            or not isinstance(value["macos_sdk"], str)
            or not re.fullmatch(r"[0-9]+(?:\.[0-9]+){1,2}", value["macos_sdk"])):
        raise ValueError("native editor toolchain provenance differs from the source policy")


def package(*, root: Path, app: Path, notice: Path, compiler_probe: Path, build_info: Path, output: Path,
            commit: str, run_id: str, attempt: str, delivery_work: Path | None = None,
            delivery_symbols: Path | None = None, dsym: Path | None = None) -> dict:
    """Package signed bytes, optionally stripping a fresh app before its final seal."""
    release_cli._run_identity(run_id, attempt)
    tree = release_cli._source_tree(root, commit)
    release_cli._check_notice(notice)
    lock = root / release_cli.LOCKFILE
    release_cli.check_public_lockfile(lock)
    compiler = release_cli.compiler_version(compiler_probe)
    toolchain = _native_toolchain(root)
    build_info_digest = check_build_info(root, build_info, commit)
    if output.is_symlink():
        raise ValueError("native editor output directory must not be linked")
    output.mkdir(parents=True, exist_ok=True)
    if any(output.iterdir()):
        raise ValueError("native editor output directory must be empty")
    archive = output / ARCHIVE
    delivery = (delivery_work, delivery_symbols, dsym)
    if any(value is not None for value in delivery):
        if not all(value is not None for value in delivery):
            raise ValueError("native editor delivery needs work, symbols and the matched dSYM")
        validate_native(app)
        app = native_producer.prepare_editor(app.resolve(), delivery_work, delivery_symbols, dsym)
    files = create_validated_archive(root, app, notice, archive, commit)
    shutil.copyfile(lock, output / NAMES[3])
    shutil.copyfile(notice, output / NAMES[4])
    checksum = release_cli.digest(archive)
    (output / NAMES[1]).write_text(f"{checksum}  {ARCHIVE}\n", encoding="ascii")
    provenance = {"schema": SCHEMA, "platform": "darwin-arm64", "source_commit": commit,
                  "source_tree": tree, "producer_run_id": run_id, "producer_attempt": attempt,
                  "bazel_version": (root / ".bazelversion").read_text().strip(),
                  "compiler_version": compiler, "inputs_sha256": _input_digests(root),
                  "generated_lock_sha256": release_cli.digest(output / NAMES[3]),
                  "archive_sha256": checksum, "archive_size": archive.stat().st_size,
                  "notice_sha256": release_cli.digest(output / NAMES[4]),
                  "license_sha256": release_cli.digest(root / "LICENSE"),
                  "native_validation": NATIVE_CHECKS, "files": files, "toolchain": toolchain,
                  "build_info_sha256": build_info_digest,
                  "resource_manifest_sha256": files[RESOURCE_MANIFEST]["sha256"]}
    (output / NAMES[2]).write_text(json.dumps(provenance, sort_keys=True, indent=2) + "\n")
    return provenance


def verify(*, root: Path, artifacts: Path, commit: str, run_id: str, attempt: str) -> dict:
    """Verify frozen ZIP, license and provenance bytes without claiming Linux runs native checks."""
    release_cli._run_identity(run_id, attempt)
    tree = release_cli._source_tree(root, commit)
    if {path.name for path in artifacts.iterdir()} != set(NAMES):
        raise ValueError("native editor artifact set differs from its contract")
    if any((artifacts / name).is_symlink() or not (artifacts / name).is_file() for name in NAMES):
        raise ValueError("native editor artifact set contains missing or linked files")
    archive = artifacts / ARCHIVE
    files = inspect_archive(archive)
    _check_app_metadata(root, files)
    _check_embedded_build_info(archive, _expected_build_info(root, commit))
    release_cli._check_notice(artifacts / NAMES[4])
    lock_digest = release_cli.check_public_lockfile(artifacts / NAMES[3])
    checksum = release_cli.digest(archive)
    if (artifacts / NAMES[1]).stat().st_size > 1024 or (artifacts / NAMES[1]).read_text() != f"{checksum}  {ARCHIVE}\n":
        raise ValueError("native editor ZIP checksum differs from retained bytes")
    provenance_path = artifacts / NAMES[2]
    if provenance_path.stat().st_size > MAX_CONTROL_BYTES:
        raise ValueError("native editor provenance is too large")
    provenance = json.loads(provenance_path.read_text())
    _check_toolchain(root, provenance.get("toolchain"))
    expected = {"schema": SCHEMA, "platform": "darwin-arm64", "source_commit": commit,
                "source_tree": tree, "producer_run_id": run_id, "producer_attempt": attempt,
                "bazel_version": (root / ".bazelversion").read_text().strip(),
                "inputs_sha256": _input_digests(root),
                "generated_lock_sha256": lock_digest, "archive_sha256": checksum,
                "archive_size": archive.stat().st_size,
                "notice_sha256": release_cli.digest(artifacts / NAMES[4]),
                "license_sha256": release_cli.digest(root / "LICENSE"),
                "native_validation": NATIVE_CHECKS, "files": files,
                "toolchain": provenance["toolchain"],
                "build_info_sha256": hashlib.sha256(_expected_build_info(root, commit)).hexdigest(),
                "resource_manifest_sha256": files[RESOURCE_MANIFEST]["sha256"]}
    result = release_cli._check_provenance(provenance, expected)
    for name, digest in (("LICENSE", expected["license_sha256"]),
                         ("NOTICE.txt", expected["notice_sha256"])):
        if files[name]["sha256"] != digest:
            raise ValueError("native editor ZIP license differs from its bound source or notice")
    return result


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    for name in ("package", "verify"):
        command = commands.add_parser(name)
        for flag in ("commit", "run-id", "attempt"):
            command.add_argument("--" + flag, required=True)
        command.add_argument("--root", type=Path, default=Path.cwd())
        if name == "package":
            for flag in ("app", "notice", "compiler-probe", "build-info", "output"):
                command.add_argument("--" + flag, type=Path, required=True)
            for flag in ("delivery-work", "delivery-symbols", "dsym"):
                command.add_argument("--" + flag, type=Path)
        else:
            command.add_argument("--artifacts", type=Path, required=True)
    args = vars(parser.parse_args())
    command = args.pop("command")
    if command == "package":
        package(**args)
    else:
        verify(**args)


if __name__ == "__main__":
    main()
