# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Tommaso Bendinelli
"""What the user drew in Thoughts, for the get_drawing tool.

A drawing is document feedback with kind "drawing" (thoughts-server protocol/document-feedback.md 10):
strokes on a PDF page, or on a snapshot of an HTML page (10.1, live pages too). An agent cannot see
strokes as points, so a drawing comes as a picture: the snapshot, or the PDF page, with the strokes on
top. The same tool runs in the connector (thoughts_connector.py get_drawing); keep the two in step.

Reads the server with this computer's device token (agent_notes.Client). Pictures need Pillow, PDF pages
pypdfium2 (requirements.txt); without them a drawing is still described, without its picture.
"""

from __future__ import annotations

import io
import re

# A Thoughts drawing link names its drawing by its feedback id: <server>/app/#/drawing/<id>.
DRAWING_LINK = re.compile(r"#/drawing/([0-9A-Fa-f-]{8,36})")
DRAWING_ID = re.compile(r"[0-9A-Fa-f][0-9A-Fa-f-]{7,35}")
SHA256 = re.compile(r"[0-9a-f]{64}")
MAX_DRAWINGS = 4
PICTURE_WIDTH = 1600
SNAPSHOT_PIXELS = 40_000_000
# The pencil's own blue, for a stroke without a colour (Mac feedbackicon.h, light mode).
PENCIL_BLUE = "#1565c0"


def drawing_reference(value: str) -> str:
    """The feedback id, or its first characters (at least 8), that a drawing link or id names, lower case;
    "" for none ("latest" too): the newest drawing. ValueError for anything else."""
    text = (value or "").strip().strip("<>\"'")
    if not text or text.lower() in ("latest", "newest", "last"):
        return ""
    found = DRAWING_LINK.search(text)
    if found:
        return found.group(1).lower()
    if DRAWING_ID.fullmatch(text):
        return text.lower()
    raise ValueError(f"{value!r} is not a drawing link (…/app/#/drawing/<id>) or id; leave drawing empty for the newest")


def created_order(value) -> str:
    return str(value or "")


def drawings(projections: list) -> list[dict]:
    """The drawings among the projections' document feedback (not deleted), newest change first."""
    out = []
    for projection in projections:
        payload = projection.get("payload") if isinstance(projection, dict) else None
        if (not isinstance(payload, dict) or projection.get("entity_type") != "document_feedback" or projection.get("deleted")
                or payload.get("deleted") or payload.get("kind") != "drawing" or not isinstance(payload.get("drawing"), dict)):
            continue
        out.append(payload)
    out.sort(key=lambda f: (created_order(f.get("updated_at") or f.get("created_at")), str(f.get("feedback_id") or "")), reverse=True)
    return out


def documents(projects: list) -> dict[str, dict]:
    """document_id -> {name, project, pdf_sha256} from the Library catalogue (GET /v1/library/projects)."""
    out: dict[str, dict] = {}
    for field in ("documents", "unpublished_documents"):
        for project in projects:
            for d in project.get(field) or []:
                if isinstance(d, dict) and d.get("document_id"):
                    out.setdefault(d["document_id"], {"name": d.get("name") or d.get("filename"), "project": project.get("name"),
                                                      "pdf_sha256": d.get("sha256")})
    return out


def snapshot_of(feedback: dict) -> dict | None:
    """The snapshot a drawing in an HTML page was made on (10.1), else None."""
    if feedback.get("view") != "html_attachment":
        return None
    snapshot = (feedback.get("drawing") or {}).get("snapshot")
    if not isinstance(snapshot, dict) or not SHA256.fullmatch(str(snapshot.get("object_sha256") or "")):
        return None
    return snapshot


def html_title(text: str) -> str:
    """An HTML page's <title>, in one line ("" without one)."""
    found = re.search(r"<title[^>]*>(.*?)</title>", text[:256 * 1024], re.IGNORECASE | re.DOTALL)
    return " ".join(found.group(1).split()) if found else ""


def place(feedback: dict, title: str) -> dict:
    """Where a drawing is: the PDF page, or the HTML page with the address it showed (a live website), its
    part (#hash) and the part of the page the picture covers."""
    anchor = feedback.get("anchor") or {}
    if feedback.get("view") == "html_attachment":
        snapshot = snapshot_of(feedback) or {}
        where = {"html_page": (anchor.get("html_attachment") or {}).get("path"), "title": title or None,
                 "address": (anchor.get("live") or {}).get("address"), "hash": (anchor.get("page_state") or {}).get("hash") or None}
        rect, size = snapshot.get("page_rect"), snapshot.get("page_size")
        if isinstance(rect, list) and len(rect) == 4 and all(isinstance(v, (int, float)) for v in rect):
            where["page_rect"] = rect
            if isinstance(size, list) and len(size) == 2 and all(isinstance(v, (int, float)) for v in size):
                where["page_size"] = size
        return where
    regions = (anchor.get("pdf") or {}).get("regions") or []
    return {"pdf_page": regions[0].get("page") if regions and isinstance(regions[0], dict) else None}


def place_words(where: dict, earlier_pdf: bool) -> str:
    if where.get("pdf_page"):
        return f"page {where['pdf_page']} of the PDF" + (" (an earlier version of it: pages may have moved since)" if earlier_pdf else "")
    words = f"HTML page “{where['title']}” ({where['html_page']})" if where.get("title") else f"HTML page {where.get('html_page')}"
    if where.get("address"):
        words += f", showing the live website {where['address']}"
    if where.get("hash"):
        words += f", at {where['hash']}"
    rect = where.get("page_rect")
    if rect:
        total = where.get("page_size")
        words += f"; the picture covers {round(rect[1])}–{round(rect[1] + rect[3])} px down the page" + (f" (of {round(total[1])} px)" if total else "")
    return words


def drawn(image: bytes, strokes: list) -> bytes:
    """@image (PNG or JPEG) at most PICTURE_WIDTH wide with @strokes (points normalized to it) on top, as PNG."""
    from PIL import Image, ImageDraw

    with Image.open(io.BytesIO(image)) as source:
        if source.format not in ("PNG", "JPEG"):
            raise ValueError(f"a snapshot is PNG or JPEG, not {source.format}")
        if source.width * source.height > SNAPSHOT_PIXELS:
            raise ValueError(f"snapshot too large ({source.width}x{source.height})")
        picture = source.convert("RGB")
    if picture.width > PICTURE_WIDTH:
        picture = picture.resize((PICTURE_WIDTH, max(1, round(picture.height * PICTURE_WIDTH / picture.width))), Image.Resampling.LANCZOS)
    draw = ImageDraw.Draw(picture)
    width = max(3, round(picture.width / 320))
    for stroke in strokes or []:
        if not isinstance(stroke, dict):
            continue
        colour = stroke.get("color") if re.fullmatch(r"#[0-9a-fA-F]{6}", str(stroke.get("color") or "")) else PENCIL_BLUE
        points = [(float(p[0]) * (picture.width - 1), float(p[1]) * (picture.height - 1))
                  for p in stroke.get("points") or [] if isinstance(p, (list, tuple)) and len(p) == 2]
        if len(points) == 1:
            x, y = points[0]
            draw.ellipse((x - width / 2, y - width / 2, x + width / 2, y + width / 2), fill=colour)
        elif points:
            draw.line(points, fill=colour, width=width, joint="curve")
    out = io.BytesIO()
    picture.save(out, "PNG", optimize=True)
    return out.getvalue()


def drawn_pdf_page(pdf: bytes, page: int, strokes: list) -> bytes:
    """Page @page (1-based) of @pdf, PICTURE_WIDTH wide, with @strokes (normalized to the page) on top, PNG."""
    import pypdfium2

    document = pypdfium2.PdfDocument(pdf)
    try:
        sheet = document[page - 1]
        try:
            rendered = sheet.render(scale=PICTURE_WIDTH / sheet.get_width()).to_pil()
        finally:
            sheet.close()
    finally:
        document.close()
    out = io.BytesIO()
    rendered.convert("RGB").save(out, "PNG")
    return drawn(out.getvalue(), strokes)


def get_drawing(client, drawing: str = "", count: int = 1) -> tuple[str, dict, list[bytes], bool]:
    """(text, structured, PNG pictures, is_error) for the get_drawing tool. @client is agent_notes.Client."""
    try:
        wanted = drawing_reference(drawing)
    except ValueError as error:
        return str(error), {"error_code": "invalid_drawing", "detail": str(error)}, [], True
    count = max(1, min(int(count or 1), MAX_DRAWINGS))
    found = drawings(client.request("GET", "/v1/projections", read_timeout=120).get("projections") or [])
    if wanted:
        chosen = [f for f in found if str(f.get("feedback_id") or "").lower().startswith(wanted)]
        if not chosen:
            detail = (f"No drawing {wanted}: it was deleted, or it has not reached the server yet (the device that drew it "
                      "uploads it at its next Sync; ask the user to Sync and call again).")
            return detail, {"error_code": "not_found", "detail": detail}, [], True
        if len(chosen) > 1:
            ids = ", ".join(str(f.get("feedback_id")) for f in chosen[:10])
            detail = f"{len(chosen)} drawings start with {wanted}: {ids}. Give the whole id."
            return detail, {"error_code": "ambiguous", "detail": detail}, [], True
    else:
        chosen = found[:count]
        if not chosen:
            return "The user has no drawings in Thoughts (or none has reached the server yet).", {"drawings": []}, [], False
    docs = documents(client.request("GET", "/v1/library/projects", read_timeout=60).get("projects") or [])
    lines, rows, pictures = [], [], []
    for record in chosen:
        anchor = record.get("anchor") or {}
        document_id = (anchor.get("pdf") or {}).get("document_id")
        doc = docs.get(document_id) or {}
        strokes = record["drawing"].get("strokes") or []
        title = ""
        page_sha256 = str((anchor.get("html_attachment") or {}).get("sha256") or "")
        if SHA256.fullmatch(page_sha256):
            try:
                title = html_title(client.request("GET", f"/v1/objects/{page_sha256}", raw=True, read_timeout=60).decode("utf-8", "replace"))
            except Exception:  # noqa: BLE001 - the page's path stands in for its title
                title = ""
        where = place(record, title)
        drawn_on = (anchor.get("pdf") or {}).get("pdf_sha256")
        earlier = bool(doc.get("pdf_sha256") and drawn_on and drawn_on != doc["pdf_sha256"])
        picture = None
        try:
            if where.get("html_page"):
                snapshot = snapshot_of(record)
                if snapshot:
                    picture = drawn(client.request("GET", f"/v1/objects/{snapshot['object_sha256']}", raw=True, read_timeout=120), strokes)
            elif where.get("pdf_page") and drawn_on:
                picture = drawn_pdf_page(client.request("GET", f"/v1/objects/{drawn_on}", raw=True, read_timeout=180), int(where["pdf_page"]), strokes)
        except Exception:  # noqa: BLE001 - the drawing is still described without its picture
            picture = None
        if picture:
            pictures.append(picture)
        created = str(record.get("created_at") or "")
        changed = record.get("updated_at")
        lines.append("\n".join([
            f"Drawing {record.get('feedback_id')}" + (f" (picture {len(pictures)} below: the page as the user saw it, with their strokes on top)"
                                                      if picture else " (no picture could be made of it)"),
            f"- Drawn: {created[:16].replace('T', ' ')} UTC" + (f", last changed {str(changed)[:16].replace('T', ' ')} UTC"
                                                               if changed and changed != record.get("created_at") else ""),
            f"- Document: {doc.get('name') or document_id}" + (f" (Project {doc['project']}, document id {document_id})" if doc else ""),
            f"- Where: {place_words(where, earlier)}",
            f"- {len(strokes)} stroke(s)" + (f"; the user wrote with it: “{record['comment']}”" if record.get("comment") else ""),
        ]))
        rows.append({"feedback_id": record.get("feedback_id"), "document_id": document_id, "document": doc.get("name"),
                     "project": doc.get("project"), "created_at": record.get("created_at"), "updated_at": record.get("updated_at"),
                     "comment": record.get("comment") or "", "strokes": len(strokes), "picture": len(pictures) if picture else None, **where})
    intro = ("The user's newest drawing" if not wanted and len(chosen) == 1 else
             f"The user's {len(chosen)} newest drawings, newest first" if not wanted else "The drawing")
    return intro + ":\n\n" + "\n\n".join(lines), {"drawings": rows}, pictures, False
