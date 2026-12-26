"""Source identity, composition integrity and legacy-link regression coverage."""
import io
import json
from pathlib import Path
import tarfile
import tempfile
import unittest
from unittest import mock

from tools import docs_site as site


class DocsSiteTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def source(self, name="release", version="0.8.0", extra=None):
        identity = {"version": version, "source_commit": "a" * 40, "run_id": 123, "attempt": 1}
        header = '<html><head><title>API</title></head><body><div id="top"><span id="projectnumber">&#160;' + version + '</span></div>'
        files = {"index.html": (header + '<h1 id="intro">Introduction</h1></body></html>').encode(),
                 "api/type.html": (header + '<h1 id="member">Type</h1></body></html>').encode(),
                 "search/data.js": b'const searchData = "' + name.encode() + b'";',
                 "reports/report.html": b'<html><head></head><body>Report</body></html>',
                 "docs-build.json": site.canonical({"source_commit": identity["source_commit"],
                                                    "source_run_id": 123, "source_attempt": 1})}
        files.update(extra or {})
        path = self.root / (name + ".tar")
        with tarfile.open(path, "w:") as tar:
            for key, data in files.items():
                info = tarfile.TarInfo(key)
                info.size = len(data)
                tar.addfile(info, io.BytesIO(data))
        identity["archive_sha256"] = site.bcr_source.digest(path)
        return path, identity

    def compose(self):
        sources = {"0.8.0": self.source(), "main": self.source("development", "0.9.0-pre")}
        output = self.root / "site"
        marker = site.compose(sources, "0.8.0", output)
        return output, marker

    def test_two_versions_have_isolated_search_and_stable_legacy_links(self):
        output, marker = self.compose()
        self.assertEqual(site.verify_site(output), marker)
        self.assertNotEqual((output / "main/search/data.js").read_bytes(), (output / "0.8.0/search/data.js").read_bytes())
        self.assertIn('/donner-svg/0.8.0/api/type.html', (output / "api/type.html").read_text())
        self.assertEqual(site.Page((output / "main/index.html").read_text()).versions, ["main"])
        self.assertEqual(site.Page((output / "0.8.0/index.html").read_text()).versions, ["0.8.0"])

    def test_the_root_holds_only_redirects_and_the_composition_metadata(self):
        output, _ = self.compose()
        root = {name for name in site.inventory(output) if not name.startswith(("0.8.0/", "main/"))}
        self.assertEqual(root, {"index.html", "api/type.html", "reports/report.html", "docs-site.json",
                                "_docs/versions.json", "_docs/selector.js", "_docs/selector.css"})
        for name in ("index.html", "api/type.html", "reports/report.html"):
            target = "/donner-svg/0.8.0/" + name
            with self.subTest(name=name):
                self.assertTrue((output / "0.8.0" / name).is_file())
                text = (output / name).read_text()
                self.assertLess(len(text), 1024)
                self.assertIn(f'<link rel="canonical" href="{target}" />', text)
                self.assertIn(f'location.replace("{target}" + location.search + location.hash)', text)
                self.assertIn(f'<noscript><meta http-equiv="refresh" content="0; url={target}" />', text)
                self.assertIn(f'<a href="{target}">', text)

    def test_only_pages_with_an_outline_reserve_its_space(self):
        extra = {"outline.html": b'<html><head></head><body><span id="projectnumber">0.8.0</span>'
                                 b'<div id="container"><div id="page-nav"></div></div></body></html>'}
        output = self.root / "outline-site"
        site.compose({"0.8.0": self.source(extra=extra), "main": self.source("development", extra=extra)},
                     "0.8.0", output)
        for version in ("0.8.0", "main"):
            head = (output / version / "outline.html").read_text().split("</head>")[0]
            self.assertIn("classList.add('docs-outline')", head)
            self.assertNotIn("docs-outline", (output / version / "index.html").read_text())

    def test_recovery_composition_labels_main_as_a_release_snapshot(self):
        source = self.source()
        output = self.root / "recovery-site"
        site.compose({"0.8.0": source, "main": source}, "0.8.0", output)
        self.assertEqual(site.read_json(output / "_docs/versions.json")["recovery_release"], "0.8.0")
        for name in ("0.8.0/index.html", "main/index.html", "0.8.0/api/type.html"):
            text = (output / name).read_text()
            self.assertIn("main (recovery snapshot from 0.8.0)", text)
            self.assertNotIn("main (development)", text)

    def test_absolute_report_links_stay_with_the_selected_version(self):
        text = '<a href="https://jwmcglynn.github.io/donner/reports/coverage/index.html">Coverage</a>'
        text += '<a href="/donner/0.8.0/index.html">Explicit release</a>'
        changed = site.version_links(text, "main", ["0.8.0", "main"], "/donner/")
        self.assertIn('href="/donner/main/reports/coverage/index.html"', changed)
        self.assertIn('href="/donner/0.8.0/index.html"', changed)

    def test_links_from_before_the_rename_move_to_the_current_address(self):
        namespace = 'xmlns:d="https://jwmcglynn.github.io/donner/ns/diagram/1"'
        for old in ("https://jwmcglynn.github.io/donner/", "/donner/",
                    "https://jwmcglynn.github.io/donner-svg/", "/donner-svg/"):
            text = f'<svg {namespace}></svg><a href="{old}reports/coverage/index.html">Coverage</a>'
            with self.subTest(old=old):
                changed = site.version_links(text, "0.8.0", ["0.8.0", "main"], "/donner-svg/")
                self.assertIn('href="/donner-svg/0.8.0/reports/coverage/index.html"', changed)
                self.assertIn(namespace, changed)
                named = f'<a href="{old}main/index.html">Development</a>'
                self.assertEqual(
                    site.version_links(named, "0.8.0", ["0.8.0", "main"], "/donner-svg/"),
                    '<a href="/donner-svg/main/index.html">Development</a>')
        other = '<a href="https://jwmcglynn.github.io/donner-editor/">Editor</a>'
        self.assertEqual(site.version_links(other, "main", ["main"], "/donner-svg/"), other)

    def test_hostile_filename_cannot_inject_markup_into_a_root_redirect(self):
        name = 'bad"><script>alert(1)</script>.html'
        page = b'<html><head></head><body><span id="projectnumber">0.8.0</span></body></html>'
        sources = {"0.8.0": self.source(extra={name: page}), "main": self.source("main")}
        output = self.root / "site"
        site.compose(sources, "0.8.0", output)
        text = (output / name).read_text()
        target = '/donner-svg/0.8.0/bad%22%3E%3Cscript%3Ealert%281%29%3C/script%3E.html'
        self.assertEqual(text, site.redirect_page(target))
        self.assertEqual(text.count("<script"), 1)
        self.assertEqual(text.count(target), 4)

    def test_a_root_redirect_encodes_quotes_and_ampersands(self):
        page = b'<html><head></head><body><span id="projectnumber">0.8.0</span></body></html>'
        output = self.root / "site"
        site.compose({"0.8.0": self.source(extra={"a&b's.html": page}), "main": self.source("main")},
                     "0.8.0", output)
        self.assertEqual((output / "a&b's.html").read_text(),
                         site.redirect_page("/donner-svg/0.8.0/a%26b%27s.html"))

    def test_page_and_anchor_inventory_describes_real_nested_pages(self):
        output, _ = self.compose()
        pages = json.loads((output / "0.8.0/_docs/pages.json").read_bytes())["pages"]
        entry = pages["api/type.html"]
        raw = (output / "0.8.0" / entry["anchors"]).read_bytes()
        self.assertEqual(site.digest(raw), entry["sha256"])
        self.assertIn("member", json.loads(raw)["anchors"])
        self.assertNotIn("missing.html", pages)

    def test_every_source_and_view_has_an_integrity_binding(self):
        output, _ = self.compose()
        manifest = json.loads((output / "_docs/versions.json").read_bytes())
        self.assertEqual(set(manifest["original_content"]), {"0.8.0", "main"})
        self.assertEqual(manifest["versions"]["main"]["identity"]["version"], "0.9.0-pre")
        (output / "main/search/data.js").write_text("changed")
        with self.assertRaisesRegex(ValueError, "files changed"):
            site.verify_site(output)

    def test_deterministic_packing_and_archive_roundtrip(self):
        output, _ = self.compose()
        first, second = self.root / "one.tar", self.root / "two.tar"
        self.assertEqual(site.pack(output, first), site.pack(output, second))
        site.unpack(first, self.root / "restored")
        self.assertEqual(site.verify_site(self.root / "restored"), site.verify_site(output))

    def test_pages_transport_accepts_reference_root_and_directories(self):
        archive = self.root / "reference.tar"
        with tarfile.open(archive, "w:", format=tarfile.GNU_FORMAT) as tar:
            for name in ("./", "./nested/"):
                info = tarfile.TarInfo(name)
                info.type, info.mode = tarfile.DIRTYPE, 0o755
                tar.addfile(info)
            for name in ("./index.html", "./nested/" + "x" * 110 + ".html"):
                info = tarfile.TarInfo(name)
                info.mode, info.size = 0o644, 4
                tar.addfile(info, io.BytesIO(b"site"))
        site.validate_pages_archive(archive)
        site.unpack(archive, self.root / "reference-restored")
        self.assertEqual((self.root / "reference-restored/index.html").read_bytes(), b"site")

    def test_packer_uses_reference_root_directories_and_gnu_long_names(self):
        root = self.root / "input"
        (root / "nested").mkdir(parents=True)
        (root / "index.html").write_text("site")
        (root / "nested" / ("x" * 110 + ".html")).write_text("long")
        archive = self.root / "packed.tar"
        site.pack(root, archive)
        with tarfile.open(archive) as tar:
            members = tar.getmembers()
        self.assertEqual(members[0].name, ".")
        self.assertTrue(members[0].isdir())
        self.assertEqual({m.name for m in members if m.isdir()}, {".", "./nested"})
        self.assertFalse(any(m.pax_headers for m in members))
        self.assertEqual(archive.read_bytes()[257:265], b"ustar  \x00")
        self.assertIn(b"././@LongLink", archive.read_bytes())
        site.validate_pages_archive(archive)

    def test_pages_transport_rejects_regular_root_aliases(self):
        for alias in (".", "./", "./.", "././"):
            with self.subTest(alias=alias):
                archive = self.root / (str(len(alias)) + ".tar")
                with tarfile.open(archive, "w:", format=tarfile.GNU_FORMAT) as tar:
                    info = tarfile.TarInfo(alias)
                    info.mode, info.size = 0o644, 4
                    tar.addfile(info, io.BytesIO(b"site"))
                with self.assertRaises(ValueError):
                    site.validate_pages_archive(archive)

    def test_pages_transport_rejects_missing_root_or_parent_directory(self):
        for root_present in (False, True):
            with self.subTest(root_present=root_present):
                archive = self.root / (str(root_present) + ".tar")
                with tarfile.open(archive, "w:", format=tarfile.GNU_FORMAT) as tar:
                    if root_present:
                        info = tarfile.TarInfo("./")
                        info.type, info.mode = tarfile.DIRTYPE, 0o755
                        tar.addfile(info)
                    info = tarfile.TarInfo("./nested/index.html")
                    info.mode, info.size = 0o644, 4
                    tar.addfile(info, io.BytesIO(b"site"))
                with self.assertRaises(ValueError):
                    site.validate_pages_archive(archive)

    def test_pages_archive_members_use_the_required_relative_prefix(self):
        output, _ = self.compose()
        archive = self.root / "pages.tar"
        site.pack(output, archive)
        with tarfile.open(archive) as tar:
            members = tar.getmembers()
        self.assertTrue(members)
        self.assertTrue(members[0].isdir())
        self.assertEqual(members[0].name, ".")
        self.assertTrue(all(member.name.startswith("./") for member in members[1:]))
        self.assertEqual({member.name.removeprefix("./") for member in members if member.isfile()},
                         set(site.inventory(output)))

    def test_pages_transport_rejects_bare_and_mixed_names_but_legacy_restore_still_works(self):
        for names in (("index.html",), ("./index.html", "nested/page.html")):
            with self.subTest(names=names):
                archive = self.root / (str(len(names)) + ".tar")
                with tarfile.open(archive, "w:") as tar:
                    root = tarfile.TarInfo("./")
                    root.type, root.mode = tarfile.DIRTYPE, 0o755
                    tar.addfile(root)
                    for name in names:
                        member = tarfile.TarInfo(name)
                        member.mode = 0o644
                        member.size = 4
                        tar.addfile(member, io.BytesIO(b"site"))
                with self.assertRaisesRegex(ValueError, "must start with ./"):
                    site.validate_pages_archive(archive)
                site.unpack(archive, self.root / ("legacy-" + str(len(names))))

    def test_pages_transport_rejects_unsafe_members_and_unreadable_files(self):
        for kind in ("traversal", "link", "duplicate", "unreadable", "empty"):
            with self.subTest(kind=kind):
                archive = self.root / (kind + ".tar")
                with tarfile.open(archive, "w:") as tar:
                    if kind != "empty":
                        root = tarfile.TarInfo("./")
                        root.type, root.mode = tarfile.DIRTYPE, 0o755
                        tar.addfile(root)
                        info = tarfile.TarInfo("./../escape" if kind == "traversal" else "./index.html")
                        info.mode = 0o600 if kind == "unreadable" else 0o644
                        if kind == "link":
                            info.type, info.linkname = tarfile.SYMTYPE, "./target"
                        tar.addfile(info)
                        if kind == "duplicate":
                            tar.addfile(info)
                with self.assertRaises(ValueError):
                    site.validate_pages_archive(archive)

    def test_pages_transport_accepts_prefixed_long_paths(self):
        root = self.root / "long"
        root.mkdir()
        (root / ("x" * 110 + ".html")).write_text("site")
        archive = self.root / "long.tar"
        site.pack(root, archive)
        site.validate_pages_archive(archive)
        with tarfile.open(archive) as tar:
            self.assertTrue(all(not member.pax_headers for member in tar.getmembers()))
            self.assertIn("./" + "x" * 110 + ".html", tar.getnames())

    def test_archive_metadata_and_order_keep_stable_chunks_before_main(self):
        import os
        output, _ = self.compose()
        first = self.root / "first.tar"
        expected = site.pack(output, first)
        for path in output.rglob("*"):
            os.utime(path, (1000000000, 1000000000))
        self.assertEqual(site.pack(output, self.root / "second.tar"), expected)
        with tarfile.open(first) as archive:
            members = archive.getmembers()
        names = [member.name.removeprefix("./") for member in members if member.isfile()]
        main = [i for i, name in enumerate(names) if name.startswith("main/")]
        stable = [i for i, name in enumerate(names) if not name.startswith(("main/", "_docs/")) and name != "docs-site.json"]
        metadata = [i for i, name in enumerate(names) if name.startswith("_docs/") or name == "docs-site.json"]
        self.assertLess(max(stable), min(main))
        self.assertLess(max(main), min(metadata))
        self.assertTrue(all(member.mtime == 0 and member.uid == 0 and member.gid == 0
                            and member.uname == "" and member.gname == "" for member in members))

    def test_version_validation_rejects_blank_or_stale_output(self):
        for label in ("", "0.8.0-pre", "0.9.0"):
            with self.subTest(label=label):
                folder = self.root / (label or "blank")
                folder.mkdir()
                (folder / "index.html").write_text('<span id="projectnumber">' + label + '</span>')
                with self.assertRaisesRegex(ValueError, "version differs"):
                    site.check_version(folder, "0.8.0")

    def test_source_archive_build_does_not_inherit_a_parent_git_identity(self):
        output = self.root / "html"
        output.mkdir()
        (output / "index.html").write_text('<span id="projectnumber">0.8.0</span>')
        with mock.patch.object(site.bcr_source, "git") as git:
            self.assertEqual(site.write_version_record(output, "0.8.0", self.root), 1)
        git.assert_not_called()
        self.assertEqual(site.read_json(output / "docs-version.json"),
                         {"schema": 1, "semantic_version": "0.8.0", "source_commit": None})

    def test_source_identity_and_optional_version_record_are_bound(self):
        archive, identity = self.source(extra={"docs-version.json": site.canonical({"schema": 1,
            "semantic_version": "0.8.0-pre", "source_commit": "a" * 40})})
        with self.assertRaisesRegex(ValueError, "recorded docs version differs"):
            site.read_source(archive, identity, self.root / "wrong")

    def test_legacy_marker_is_accepted_but_wrong_source_is_rejected(self):
        archive, identity = self.source()
        identity["source_commit"] = "b" * 40
        with self.assertRaisesRegex(ValueError, "marker does not match"):
            site.read_source(archive, identity, self.root / "wrong")

    def test_missing_stable_main_and_mislabeled_release_are_rejected(self):
        archive, identity = self.source()
        for sources in ({"0.8.0": (archive, identity)}, {"main": (archive, identity)},
                        {"0.8.0": (archive, {**identity, "version": "0.9.0"}), "main": (archive, identity)}):
            with self.subTest(keys=list(sources)), self.assertRaises(ValueError):
                site.compose(sources, "0.8.0", self.root / "bad")
            if (self.root / "bad").exists():
                import shutil
                shutil.rmtree(self.root / "bad")

    def test_archive_rejects_traversal_links_and_duplicate_files(self):
        for kind in ("traversal", "link", "duplicate"):
            path = self.root / (kind + ".tar")
            with tarfile.open(path, "w:") as tar:
                member = tarfile.TarInfo("../escape" if kind == "traversal" else "index.html")
                if kind == "link":
                    member.type = tarfile.SYMTYPE
                    member.linkname = str(self.root / "link-target")
                tar.addfile(member)
                if kind == "duplicate":
                    tar.addfile(member)
            with self.subTest(kind=kind), self.assertRaisesRegex(ValueError, "unsafe|duplicate"):
                site.unpack(path, self.root / kind)

    def test_reserved_routes_and_output_reuse_are_rejected(self):
        archive, identity = self.source(extra={"main/index.html": b"nested"})
        with self.assertRaisesRegex(ValueError, "composition paths"):
            site.read_source(archive, identity, self.root / "nested")
        with self.assertRaisesRegex(ValueError, "already exist"):
            site.empty(self.root)

    def test_file_and_total_size_limits_are_enforced(self):
        archive, _ = self.source()
        with mock.patch.object(site, "MAX_FILE", 2), self.assertRaisesRegex(ValueError, "size limit"):
            site.unpack(archive, self.root / "limited")

    def test_an_oversized_site_is_refused_with_the_size_of_every_version(self):
        output, _ = self.compose()
        archive = self.root / "fits.tar"
        site.pack(output, archive)
        size = archive.stat().st_size
        parts = (r"0\.8\.0: [\d,]+ bytes, \d+ files and directories; "
                 r"main: [\d,]+ bytes, \d+ files and directories; "
                 r"root: [\d,]+ bytes, \d+ files and directories$")
        with mock.patch.object(site, "MAX_SITE", size - 1), self.assertRaisesRegex(
                ValueError, f"{size:,} bytes of at most {size - 1:,} and .*; " + parts):
            site.pack(output, self.root / "oversized.tar")
        sources = {"0.8.0": self.source(), "main": self.source("development", "0.9.0-pre")}
        content = sum(path.stat().st_size for path in output.rglob("*") if path.is_file())
        # Composition checks the size before it writes docs-site.json.
        members = sum(1 for _ in output.rglob("*")) - 1
        for limit, value in (("MAX_SITE", content), ("MAX_FILES", members)):
            with self.subTest(limit=limit), mock.patch.object(site, limit, value), \
                 self.assertRaisesRegex(ValueError, "too large to publish: .*; " + parts):
                site.compose(sources, "0.8.0", self.root / ("over-" + limit))

    def test_navigation_inputs_cannot_escape_the_site(self):
        for path in ("../x", "/x", "a//b", "a/./b", "%2e%2e/x", "x?next=y", "x\\y", "x#y"):
            with self.subTest(path=path), self.assertRaises(ValueError):
                site.safe_path(path)
        self.assertEqual(site.safe_path("api/type.html"), "api/type.html")


if __name__ == "__main__":
    unittest.main()
