"""Unit tests for tools/vectorize/vectorize.py structural cleanliness auditing."""

import os
import tempfile
import unittest

import vectorize


class VectorizeAuditTests(unittest.TestCase):
    def test_clean_svg_passes_audit(self) -> None:
        svg = (
            '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">'
            '<g id="badge"><path id="mark" d="M 8 8 L 56 8 L 32 56 Z" fill="#2563eb"/></g>'
            "</svg>"
        )
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "clean.svg")
            with open(path, "w", encoding="utf-8") as f:
                f.write(svg)
            audit = vectorize.audit_svg_structure(path)
            self.assertTrue(audit["clean_vector"])
            self.assertFalse(audit["has_embedded_raster"])
            self.assertEqual(audit["named_group_count"], 1)
            self.assertEqual(audit["path_count"], 1)

    def test_embedded_base64_image_fails_cleanliness(self) -> None:
        svg = (
            '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">'
            '<image width="64" height="64" href="data:image/png;base64,iVBORw0KGgo="/>'
            "</svg>"
        )
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "dirty.svg")
            with open(path, "w", encoding="utf-8") as f:
                f.write(svg)
            audit = vectorize.audit_svg_structure(path)
            self.assertFalse(audit["clean_vector"])
            self.assertTrue(audit["has_embedded_raster"])
            self.assertGreaterEqual(audit["embedded_raster_count"], 1)

    def test_doctype_entity_rejected(self) -> None:
        svg = '<!DOCTYPE svg [<!ENTITY x "y">]><svg xmlns="http://www.w3.org/2000/svg"/>'
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "dtd.svg")
            with open(path, "w", encoding="utf-8") as f:
                f.write(svg)
            with self.assertRaises(ValueError):
                vectorize.audit_svg_structure(path)


if __name__ == "__main__":
    unittest.main()
