# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Tommaso Bendinelli
"""get_drawing (drawings.py), against a fake server. Needs Pillow and pypdfium2."""

import hashlib
import io
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import drawings  # noqa: E402

try:
    from PIL import Image
    import pypdfium2  # noqa: F401
except ImportError:  # pragma: no cover - the MCP venv without the picture packages
    Image = None


def png(size, colour="white") -> bytes:
    out = io.BytesIO()
    Image.new("RGB", size, colour).save(out, "PNG")
    return out.getvalue()


def html_drawing(feedback_id, snapshot_sha256, strokes, created_at, **extra) -> dict:
    payload = {"feedback_id": feedback_id, "kind": "drawing", "view": "html_attachment", "comment": "", "polarity": "neutral",
               "created_at": created_at, "updated_at": created_at, "deleted": False,
               "anchor": {"pdf": {"document_id": "doc-1", "pdf_sha256": "b" * 64, "regions": []},
                          "html_attachment": {"path": "docs-x/tex/support/html/results.html", "sha256": extra.pop("page_sha256", "d" * 64)},
                          "page_state": {"hash": "#plots"}},
               "drawing": {"strokes": strokes, "snapshot": {"object_sha256": snapshot_sha256, "media_type": "image/png", "width": 400, "height": 200}}}
    payload.update(extra)
    return {"entity_type": "document_feedback", "deleted": False, "payload": payload}


class FakeClient:
    def __init__(self, projections, objects):
        self.projections, self.objects, self.paths = projections, objects, []

    def request(self, method, path, raw=False, read_timeout=30.0, **_):
        self.paths.append(path)
        if path == "/v1/projections":
            return {"projections": self.projections}
        if path == "/v1/library/projects":
            return {"projects": [{"name": "Benchmark", "documents": [{"document_id": "doc-1", "name": "Results notes", "sha256": "b" * 64}]}]}
        if path.startswith("/v1/objects/") and raw:
            return self.objects[path.rsplit("/", 1)[1]]
        raise AssertionError(path)


@unittest.skipIf(Image is None, "needs Pillow and pypdfium2")
class GetDrawingTest(unittest.TestCase):
    def test_a_reference_is_a_link_an_id_or_nothing(self):
        ref = drawings.drawing_reference
        self.assertEqual(ref(""), "")
        self.assertEqual(ref("latest"), "")
        self.assertEqual(ref("see https://thoughts.example.org/app/#/drawing/A1D2F4A5 please"), "a1d2f4a5")
        self.assertEqual(ref("a1d2f4a5-7c0e"), "a1d2f4a5-7c0e")
        for junk in ("hello", "a1d2", "https://thoughts.example.org/app/#/library"):
            with self.assertRaises(ValueError):
                ref(junk)

    def test_the_newest_drawing_comes_as_the_page_with_its_strokes(self):
        snapshot = png((400, 200))
        snapshot_sha = hashlib.sha256(snapshot).hexdigest()
        stub = b"<!doctype html><title> Benchmark\n results</title>"
        stub_sha = hashlib.sha256(stub).hexdigest()
        older = html_drawing("a1d2f4a5-0000", snapshot_sha, [{"points": [[0.1, 0.5], [0.9, 0.5]]}], "2026-12-15T10:00:00Z")
        newer = html_drawing("b2d2f4a5-0000", snapshot_sha, [{"points": [[0.5, 0.1], [0.5, 0.9]], "color": "#c62828"}],
                             "2026-12-15T11:00:00Z", comment="why two columns", page_sha256=stub_sha)
        newer["payload"]["anchor"]["live"] = {"address": "https://example.org/results/"}
        newer["payload"]["drawing"]["snapshot"].update(page_rect=[0, 1250, 1200, 800], page_size=[1200, 3000])
        deleted = html_drawing("c3d2f4a5-0000", snapshot_sha, [], "2026-12-15T12:00:00Z", deleted=True)
        client = FakeClient([older, newer, deleted, {"entity_type": "review_card", "payload": {}}], {snapshot_sha: snapshot, stub_sha: stub})

        text, structured, pictures, failed = drawings.get_drawing(client)
        self.assertFalse(failed)
        self.assertEqual([r["feedback_id"] for r in structured["drawings"]], ["b2d2f4a5-0000"])
        self.assertTrue(text.startswith("The user's newest drawing:\n\nDrawing b2d2f4a5-0000 (picture 1 below"))
        self.assertIn("- Document: Results notes (Project Benchmark, document id doc-1)", text)
        self.assertIn("- Where: HTML page “Benchmark results” (docs-x/tex/support/html/results.html), showing the live website "
                      "https://example.org/results/, at #plots; the picture covers 1250–2050 px down the page (of 3000 px)", text)
        self.assertIn("the user wrote with it: “why two columns”", text)
        self.assertEqual(len(pictures), 1)
        self.assertEqual(Image.open(io.BytesIO(pictures[0])).convert("RGB").getpixel((200, 100)), (0xC6, 0x28, 0x28))

        _, by_link, pictures, _ = drawings.get_drawing(client, "https://thoughts.example.org/app/#/drawing/a1d2f4a5")
        self.assertEqual([r["feedback_id"] for r in by_link["drawings"]], ["a1d2f4a5-0000"])
        self.assertEqual(Image.open(io.BytesIO(pictures[0])).convert("RGB").getpixel((200, 100)), (0x15, 0x65, 0xC0))
        text, both, _, _ = drawings.get_drawing(client, count=9)
        self.assertEqual([r["feedback_id"] for r in both["drawings"]], ["b2d2f4a5-0000", "a1d2f4a5-0000"])
        self.assertTrue(text.startswith("The user's 2 newest drawings, newest first:"))
        _, missing, _, failed = drawings.get_drawing(client, "deadbeef")
        self.assertTrue(failed)
        self.assertEqual(missing["error_code"], "not_found")
        _, invalid, _, failed = drawings.get_drawing(client, "the red one")
        self.assertTrue(failed)
        self.assertEqual(invalid["error_code"], "invalid_drawing")

    def test_a_drawing_on_a_pdf_comes_on_its_page(self):
        pdf = io.BytesIO()
        Image.new("RGB", (400, 600), "white").save(pdf, "PDF")
        pdf_sha = hashlib.sha256(pdf.getvalue()).hexdigest()
        record = {"entity_type": "document_feedback", "deleted": False, "payload": {
            "feedback_id": "d4d2f4a5-0000", "kind": "drawing", "comment": "", "created_at": "2026-12-15T12:00:00Z",
            "updated_at": "2026-12-15T12:00:00Z", "drawing": {"strokes": [{"points": [[0.1, 0.5], [0.9, 0.5]]}]},
            "anchor": {"pdf": {"document_id": "doc-1", "pdf_sha256": pdf_sha, "regions": [{"page": 1, "rect": [0, 0, 1, 1]}]}}}}
        text, structured, pictures, failed = drawings.get_drawing(FakeClient([record], {pdf_sha: pdf.getvalue()}))
        self.assertFalse(failed)
        self.assertEqual(structured["drawings"][0]["pdf_page"], 1)
        self.assertIn("- Where: page 1 of the PDF (an earlier version of it: pages may have moved since)", text)
        picture = Image.open(io.BytesIO(pictures[0])).convert("RGB")
        self.assertEqual(picture.width, 1600)
        self.assertEqual(picture.getpixel((800, picture.height // 2)), (0x15, 0x65, 0xC0))
        self.assertEqual(picture.getpixel((800, 20)), (255, 255, 255))

    def test_no_drawing_yet(self):
        text, structured, pictures, failed = drawings.get_drawing(FakeClient([], {}))
        self.assertFalse(failed)
        self.assertEqual((structured, pictures), ({"drawings": []}, []))
        self.assertIn("no drawings", text)


if __name__ == "__main__":
    unittest.main()
