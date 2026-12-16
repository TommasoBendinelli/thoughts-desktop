# SPDX-License-Identifier: GPL-2.0-or-later
"""Local, synthetic reader handoffs. No live sessions, network or real notes."""
import datetime as dt
import json
from pathlib import Path
import tempfile
import unittest
from unittest import mock
import uuid

import edit_context as ec
import server


class ReaderTest(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        (self.root / ".thoughts").mkdir()
        self.main = self.root / "docs-paper" / "main.tex"
        self.main.parent.mkdir()
        self.main.write_bytes(b"\\section{Background}\r\n\\section{Teaching}\r\n\\subsection{Old}\r\n"
                              b"\\input{chapter}\r\n\\section{Next}\r\nOther subject.\r\n")
        self.chapter = self.main.with_name("chapter.tex")
        self.chapter.write_text("\\subsection{Distillation}\n\\ReviewCardMaskStart{card-1}{1}%\n"
                                "A teacher provides \\emph{target} tokens.\n\\ReviewCardMaskEnd{card-1}{1}%\n"
                                "This phrase repeats.\nThis phrase repeats.\n"
                                "\\agentProposedEdit[created=2026]{id}{why}{old}{\nPending update.}\n")
        self.catalogue = self.root / ".thoughts/library-projects.json"
        self.catalogue.write_text(json.dumps({"projects": [{"documents": [
            {"filename": "paper.pdf", "document_id": "doc1", "source_file": "docs-paper/main.tex"}]}]}))
        self.entry = {"document_id": "doc1", "document_filename": "paper.pdf", "title": "Copy for agent: example",
                      "message": 'Source: /untrusted/path.tex\n- Disliked (page 5): "A teacher provides target tokens." — rewrite\n'
                                 '- Question (page 5): "This phrase repeats." — What?\n'
                                 '- Question (page 5): "Pending update." — What?\n'
                                 '- Question (page 5): "Other subject." — Done (resolved)\n'}
        self.note_id = str(uuid.uuid4())

    def test_local_hash_includes_card_guards_and_repeated_quote(self):
        result = ec.for_note(self.root, self.entry)
        self.assertEqual([target["status"] for target in result["targets"]], ["unique", "ambiguous", "protected"])
        src, = result["sources"]
        self.assertEqual(src["source"], str(self.chapter))
        self.assertEqual(src["expected_source_sha256"], ec.sha(self.chapter.read_bytes()))
        self.assertEqual(result["targets"][0]["start_line"], 3)
        self.assertEqual(result["targets"][0]["end_line"], 4)
        self.assertEqual(src["passages"][0]["protected"]["2"], "review_card:card-1")
        self.assertEqual(src["passages"][-1]["protected"]["8"], "pending_proposal")

    def test_stale_or_truncated_feedback_never_claims_an_exact_match(self):
        self.entry["message"] += "On screen: an earlier version of this PDF\n"
        result = ec.for_note(self.root, self.entry)
        self.assertIn("earlier_pdf_verify_against_current_source", result["warnings"])
        self.assertEqual(result["targets"][0]["status"], "candidate")
        result = ec.context(self.root, "doc1", targets=[("selection", "A teacher…")])
        self.assertFalse(result["sources"])

    def test_section_and_raw_crlf_digest(self):
        result = ec.context(self.root, "paper.pdf", section="2.2")
        self.assertEqual([s["source"] for s in result["sources"]], [str(self.chapter)])
        self.assertEqual(ec.context(self.root, "paper.pdf", section="3")["sources"][0]["expected_source_sha256"],
                         ec.sha(self.main.read_bytes()))
        self.assertEqual(ec.context(self.root, "paper.pdf", section="2.4")["warnings"], ["section_not_found"])

    def baseline(self, days=0):
        relative = self.chapter.relative_to(self.root).as_posix()
        target = self.root / ".runtime/agent-baselines" / (ec.sha(relative.encode()) + ".json")
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(json.dumps({"v": 1, "sha256": ec.sha(self.chapter.read_bytes()),
            "accepted_at": (dt.datetime.now(dt.timezone.utc)-dt.timedelta(days=days)).isoformat(),
            "lines": [ec.sha(s.encode()) for s in self.chapter.read_text().split("\n")]}))

    async def test_polish_since_last_acceptance(self):
        self.baseline()
        self.chapter.write_text(self.chapter.read_text().replace("A teacher provides", "My wording gives"))
        with mock.patch.object(server.agent_notes, "library_pdf_dir", return_value=self.root/"current_pdfs"):
            r = await server.get_edit_context("paper.pdf", section="2.2", scope="my_recent_edits")
        source, = r.structuredContent["sources"]
        self.assertEqual(source["changed_since_acceptance"], [3])
        self.entry.update(title="Polish English: example", message="Description\nPolish my recent edits. Make proposals.")
        r = ec.for_note(self.root, self.entry)
        self.assertEqual(next(src for src in r["sources"] if src["source"] == str(self.chapter))["changed_since_acceptance"], [3])
        self.baseline(8)
        r = ec.context(self.root, "paper.pdf", section="2.2", recent=True)
        self.assertFalse(r["sources"][0]["passages"])
        self.assertIn("no_recent_acceptance_baseline", r["warnings"])

    def test_untrusted_paths_cycles_and_generated_content(self):
        self.main.write_text("\\input{main}\n\\input{../file}\n\\input{secret}\n")
        (self.main.parent / "secret.tex").symlink_to(self.chapter)
        r = ec.context(self.root, "paper.pdf", targets=[("selection", "A teacher")])
        self.assertIn("incomplete_include_graph", r["warnings"])
        self.assertFalse(r["sources"])
        self.catalogue.write_text(self.catalogue.read_text().replace("docs-paper/main.tex", "../secret.tex"))
        self.assertFalse(ec.context(self.root, "paper.pdf")["sources"])
        self.assertFalse(ec.context(self.root, str(self.chapter))["sources"])

    def test_markdown_and_display_math(self):
        marks = ec.protected(["<!-- thoughts:v1:start review:abc:answer:1 -->",
                              "<!-- thoughts:agent-proposal:v2:start", "id: x", "-->", "edited",
                              "<!-- thoughts:agent-proposal:v2:end x -->", "\\[", "x", "\\]", "plain"])
        self.assertEqual(marks[1], "review_card:abc")
        self.assertEqual(marks[5], "pending_proposal")
        self.assertEqual(marks[8], "display_math")
        self.assertNotIn(10, marks)

    async def read(self, *, handoff=True, image=None, taken=False):
        a = server.agent_notes
        operations = []
        note = dict(self.entry, note_id=self.note_id, image_url="unused", created_at="2026-12-16T10:00:00Z",
                    origin={"kind": "phone_page", "copy_for_agent": handoff})
        class Client:
            def get_note(_, note_id):
                operations.append("note")
                return note

            def download(_, url):
                operations.append("download")
                return b"synthetic image"

        def claim(*args):
            operations.append("claim")
            return {"state": "taken" if taken else "yours"}

        def rules():
            operations.append("rules")
            return {"text": "example rules"}
        with (mock.patch.object(a, "default_client", return_value=Client()),
              mock.patch.object(a, "notes_root", return_value=self.root/"notes"),
              mock.patch.object(a, "library_pdf_dir", return_value=self.root/"current_pdfs"),
              mock.patch.object(server, "this_conversation_id", return_value=str(uuid.uuid4())),
              mock.patch.object(a, "claim_item", side_effect=claim),
              mock.patch.object(a, "answering_rules", side_effect=rules)):
            result = await server.get_note(self.note_id, include_note_image=image)
        return result.structuredContent, operations

    async def test_claim_is_kept_rules_and_image_are_lazy(self):
        result, calls = await self.read()
        self.assertEqual(calls, ["note", "claim"])
        self.assertFalse(result["image_included"])
        self.assertEqual(result["edit_context"]["targets"][0]["start_line"], 3)
        result, calls = await self.read(image=True)
        self.assertEqual(calls, ["note", "download", "claim"])
        self.assertTrue(result["image_included"])

    async def test_no_edit_context_when_another_session_claimed(self):
        result, _ = await self.read(taken=True)
        self.assertNotIn("edit_context", result)
        self.assertNotIn("next_step", result)

    async def test_normal_pages_and_drawings_keep_images(self):
        result, calls = await self.read(handoff=False)
        self.assertTrue(result["image_included"])
        self.assertEqual(calls, ["note", "download", "claim", "rules"])
        self.assertEqual(result["answering_rules"], "example rules")
        self.entry["message"] += "- Drawing (page 5)\n"
        result, _ = await self.read()
        self.assertTrue(result["image_included"])

    async def test_polish_no_checkpoint_requests_a_selection(self):
        self.entry.update(title="Polish English: example", message="Paper\nPolish my recent edits. Make proposals.")
        result, _ = await self.read()
        self.assertIn("select", result["next_step"])
        self.assertIn("no_identifiable_recent_edits", result["edit_context"]["warnings"])

    def test_preexisting_lines_and_deleted_text_are_not_new(self):
        self.baseline()
        self.chapter.write_text("This phrase repeats.\nA teacher provides \\emph{target} tokens.\n")
        result = ec.context(self.root, "doc1", recent=True)
        self.assertFalse(any(x["passages"] for x in result["sources"]))

    def test_recheck_stale_hash_and_clamped_output(self):
        first = ec.for_note(self.root, self.entry)["sources"][0]
        self.chapter.write_text("long " * 6000 + "A teacher provides target tokens.\n")
        r = ec.for_note(self.root, self.entry)
        self.assertNotEqual(first["expected_source_sha256"], r["sources"][0]["expected_source_sha256"])
        self.assertIn("context_truncated", r["warnings"])
        self.assertEqual(r["targets"][0]["status"], "needs_review")

    def test_generated_files_have_no_edit_context(self):
        self.main.write_text("% Generated artifact\nDo not edit\n")
        self.assertEqual(ec.context(self.root, "doc1")["warnings"], ["generated_source"])
