# SPDX-License-Identifier: GPL-2.0-or-later
"""Read current proposal coordinates from the *local* edition of a Thoughts document.

Never open a path found in a message. Map the document through the local catalogue.
Matching is advisory: an authoring command still validates every range and the hash.
"""
from __future__ import annotations

import datetime as dt
import hashlib
import json
import re
import unicodedata
from pathlib import Path

MAX_BYTES = 4 * 1024 * 1024
MAX_CHARS = 24000
MAX_FILES = 48
HEADING = re.compile(r"^\s*\\((?:sub){0,2}section)(\*?)(?:\[[^]]*\])?\s*\{(.+?)\}|^(#{1,6})\s+(.+)")
INCLUDE = re.compile(r"^\s*\\(?:input|include)\s*\{([^{}\\%]+)\}")
CARD = re.compile(r"\\ReviewCardMask(?:Start|End)\{([^}]+)\}|<!-- thoughts:v1:(?:start|end) review:([^: ]+)")
FEEDBACK = re.compile(r'^- (Disliked|Liked|Question)(?: \(page (\d+)\))?: "(.*?)"(?: — .*| \[.*|)$')
MATH = re.compile(r"\\begin\{(?:align|equation|gather|multline|displaymath)\*?\}|\\\[|\$\$")
DIGEST = re.compile("[0-9a-f]{64}")


def sha(data):
    return hashlib.sha256(data).hexdigest()


def safe_file(root, relative):
    path = Path(relative)
    if path.is_absolute() or ".." in path.parts or not path.name:
        raise ValueError("unsafe_path")
    candidate = root / path
    if candidate.resolve(strict=True) != candidate or not candidate.is_file():
        raise ValueError("unavailable_path")
    return candidate


def catalogue_entry(root, document, filename=None):
    path = safe_file(root, ".thoughts/library-projects.json")
    if path.stat().st_size > 64 * 1024 * 1024:
        raise ValueError("catalogue_too_large")
    projects = json.loads(path.read_bytes())["projects"]
    matches = set()
    for project in projects:
        for key in ("documents", "unpublished_documents"):
            for item in project.get(key) or ():
                name = item.get("filename")
                if document not in (name, item.get("document_id")):
                    continue
                if filename and filename != name:
                    continue
                source = item.get("source_file")
                if source:
                    matches.add(source)
    if len(matches) != 1:
        raise ValueError("ambiguous_document" if matches else "no_local_source")
    relative = Path(matches.pop())
    if (len(relative.parts) < 2 or relative.suffix.lower() not in (".md", ".markdown", ".tex")
            or "generated" in relative.parts or ".runtime" in relative.parts):
        raise ValueError("unsupported_source")
    return safe_file(root, relative)


def tokens(text):
    # Conservative PDF-to-source matching. Don't allow a partial word or fuzzy
    # near match to silently choose one of several plausible occurrences.
    text = re.sub(r'(?<!\\)%.*', '', text)
    text = re.sub(r'\\(?:emph|textbf|textit|texttt|textsf|underline|mbox)\s*(?=\{)', '', text)
    return re.findall(r'\w+', unicodedata.normalize("NFKC", text).casefold())


def protected(lines):
    """Mark pending wrappers and structural lines. Leave a malformed wrapper closed to edits."""
    found = {}
    depth = groups = 0
    pending = None
    in_math = False
    for n, line in enumerate(lines, 1):
        code = re.split(r"(?<!\\)%", line, maxsplit=1)[0]
        start = code.find("\\agentProposedEdit")
        if not pending and start >= 0:
            pending = "tex"
            code = code[start + len("\\agentProposedEdit"):]
            depth = groups = 0
        if "<!-- thoughts:agent-proposal:" in line and ":start" in line:
            pending = "md"
        if pending:
            found[n] = "pending_proposal"
            if pending == "md" and "<!-- thoughts:agent-proposal:" in line and ":end" in line:
                pending = None
            elif pending == "tex":
                for ch in re.findall(r"(?<!\\)[{}]", code):
                    depth += 1 if ch == "{" else -1
                    if depth == 0:
                        groups += 1
                        if groups == 4:
                            pending = None
                            break
            continue
        marker = CARD.search(code)
        if marker:
            found[n] = "review_card:" + (marker[1] or marker[2])
        elif in_math or MATH.search(code):
            found[n] = "display_math"
            if re.search(r"\\end\{(?:align|equation|gather|multline|displaymath)\*?\}|\\\]", code):
                in_math = False
            elif "$$" in code:
                in_math ^= bool(code.count("$$") % 2)
            else:
                in_math = True
        elif HEADING.match(code) or INCLUDE.match(code) or code.startswith(("\\begin{document}", "\\end{document}")):
            found[n] = "structure"
    return found


def changed(root, relative, lines):
    """Hash-only comparison, never a claim of authorship. The last accepted
    version can include previous manual changes. Capture no content here."""
    try:
        path = safe_file(root, ".runtime/agent-baselines/" + sha(relative.encode()) + ".json")
        if path.stat().st_size > MAX_BYTES:
            return None
        base = json.loads(path.read_bytes())
        old = base["lines"]
        when = dt.datetime.fromisoformat(base["accepted_at"].replace("Z", "+00:00"))
        age = dt.datetime.now(dt.timezone.utc) - when
        if (base["v"] != 1 or not isinstance(old, list) or not 0 < len(old) <= 50000
                or not dt.timedelta(minutes=-1) <= age <= dt.timedelta(days=7)
                or not all(DIGEST.fullmatch(value) for value in old) or not DIGEST.fullmatch(base["sha256"])):
            return None
        new = [sha(line.encode()) for line in lines]
        old_lines = set(old)
        # Reordered original lines have not been rewritten. Exclude them as
        # well as unchanged accepted replacements and deletion-only diffs.
        candidates = {n + 1 for n, digest in enumerate(new) if digest not in old_lines and lines[n].strip()}
        return base["accepted_at"], candidates
    except (OSError, KeyError, TypeError, ValueError, AttributeError, RuntimeError):
        return None


def load_sources(root, main):
    """Follow literal local TeX includes in reading order, bounded and cycle-safe."""
    files, ordered, warnings = {}, [], set()
    size = 0

    def visit(path):
        nonlocal size
        if path in files or len(files) >= MAX_FILES or path.stat().st_size + size > MAX_BYTES:
            warnings.add("incomplete_include_graph")
            return
        with path.open("rb") as stream:
            data = stream.read(MAX_BYTES + 1 - size)
        size += len(data)
        if size > MAX_BYTES or b"\x00" in data or data.count(b"\n") >= 50000:
            raise ValueError("unsupported_source")
        if data.startswith((b"% Generated artifact", b"% Generated by ")):
            raise ValueError("generated_source")
        lines = data.decode().replace("\r\n", "\n").split("\n")
        marks = protected(lines)
        files[path] = (sha(data), lines, marks)
        for n, line in enumerate(lines, 1):
            if len(ordered) >= 100000:
                raise ValueError("source_too_large")
            ordered.append((path, n, line))
            if path.suffix != ".tex" or marks.get(n) == "pending_proposal":
                continue
            match = INCLUDE.match(line)
            if not match:
                continue
            name = Path(match[1])
            if not name.suffix:
                name = name.with_suffix(".tex")
            if name.suffix != ".tex" or "generated" in name.parts or name.is_absolute() or ".." in name.parts:
                warnings.add("incomplete_include_graph")
                continue
            for directory in dict.fromkeys((main.parent, path.parent)):
                try:
                    child = safe_file(main.parent, directory.relative_to(main.parent) / name)
                except (OSError, ValueError):
                    continue
                visit(child)
                break
            else:
                warnings.add("incomplete_include_graph")
    visit(main)
    return files, ordered, warnings


def section_rows(ordered, files, section):
    if not section:
        return ordered
    if not section.strip().rstrip("."):
        raise ValueError("section_not_found")
    counters = [0] * 6
    headings = []
    for i, (path, n, line) in enumerate(ordered):
        match = HEADING.match(line)
        if not match or files[path][2].get(n) == "pending_proposal":
            continue
        level = len(match[4]) if match[4] else match[1].count("sub") + 1
        if not match[2]:
            counters[level-1] += 1
            counters[level:] = [0] * (6-level)
        number = "" if match[2] else ".".join(map(str, counters[:level]))
        headings.append((i, level, number, match[3] or match[5]))
    matches = [(i, depth) for i, depth, number, title in headings
               if section.strip().rstrip(".") == number or section.strip().casefold() == title.strip().casefold()]
    if len(matches) != 1:
        raise ValueError("ambiguous_section" if matches else "section_not_found")
    i, depth = matches[0]
    end = next((j for j, level, *_ in headings if j > i and level <= depth), len(ordered))
    return ordered[i:end]


def feedback_of(message):
    out = []
    for line in message.splitlines():
        if line.startswith('Selected text: "') and line.endswith('"'):
            out.append(("selection", line[len('Selected text: "'):-1]))
        elif line.startswith('My question (page ') and ' about "' in line and line.endswith('":'):
            out.append(("question", line.split(' about "', 1)[1][:-2]))
        elif match := FEEDBACK.match(line):
            if not line.endswith(" (resolved)"):
                out.append((match[1].lower(), match[3]))
    return list(dict.fromkeys(out))


def match_quotes(rows, targets, warnings):
    corpus, locations = [], []
    for path, n, line in rows:
        words = tokens(line)
        if len(corpus) + len(words) > 300000:
            raise ValueError("source_too_large")
        corpus.extend(words)
        locations.extend([(path, n)] * len(words))
    # An index of word offsets lets many annotations share one scan.
    index = {}
    for i, word in enumerate(corpus):
        index.setdefault(word, []).append(i)
    result, hits = [], {}
    for kind, quote in targets[:48]:
        words = tokens(quote)
        item = {"kind": kind, "quote": quote[:300]}
        result.append(item)
        if not words or quote.endswith("…") or len(words) > 512 or len(quote) > 3000:
            item["status"] = "needs_review"
            continue
        positions = index.get(words[0], [])
        if len(positions) > 10000 or len(positions)*len(words) > 150000:
            item["status"] = "ambiguous"
            continue
        matches = []
        for pos in positions:
            if corpus[pos:pos+len(words)] == words:
                matches.append(pos)
                if len(matches) > 1:
                    break
        if len(matches) != 1:
            item["status"] = "ambiguous" if matches else "unmatched"
            continue
        loc = locations[matches[0]:matches[0]+len(words)]
        path, start = loc[0]
        end = loc[-1][1] + 1
        if any(p != path for p, _ in loc) or end-start > 40:
            item["status"] = "needs_review"
            continue
        hits.setdefault(path, set()).update(range(start, end))
        item.update(status="candidate" if warnings else "unique", source=str(path), start_line=start, end_line=end)
    if len(targets) > len(result):
        warnings.add("target_limit")
    return result, hits


def context(root, document, *, filename=None, section=None, targets=(), recent=False, earlier=False):
    """1-based, end-exclusive source lines. No note or source changes."""
    try:
        root = root.resolve(strict=True)
        main = catalogue_entry(root, document, filename)
        files, ordered, warnings = load_sources(root, main)
        rows = section_rows(ordered, files, section)
        if earlier:
            warnings.add("earlier_pdf_verify_against_current_source")
        if section:
            warnings.add("check_inferred_section_numbering")
        results, hits = match_quotes(rows, targets, warnings) if targets else ([], {})
        if not targets:
            for path, n, line in rows:
                hits.setdefault(path, set()).add(n)
        sources, remaining = [], MAX_CHARS
        for path, selection in hits.items():
            digest, lines, marks = files[path]
            relative = path.relative_to(root).as_posix()
            source = {"source": str(path), "expected_source_sha256": digest, "passages": []}
            sources.append(source)
            diff = changed(root, relative, lines)
            if diff:
                source["accepted_at"] = diff[0]
                eligible = sorted((selection & diff[1]) - marks.keys())
                source["changed_since_acceptance"] = eligible[:100]
                if len(eligible) > 100:
                    warnings.add("recent_edits_truncated")
                if recent:
                    selection = set(eligible[:100])
            elif recent:
                warnings.add("no_recent_acceptance_baseline")
                selection = set()
            for item in results:
                if item.get("source") == str(path) and any(n in marks for n in range(item["start_line"], item["end_line"])):
                    item["status"] = "protected"
            spans = []
            for n in sorted(selection):
                first, end = max(1, n-2), min(len(lines)+1, n+3)
                if spans and first <= spans[-1][1]:
                    spans[-1][1] = end
                else:
                    spans.append([first, end])
            for first, end in spans:
                if remaining <= 0 or len(source["passages"]) == 32:
                    warnings.add("context_truncated")
                    break
                block = []
                for n in range(first, end):
                    if len(lines[n-1])+1 > remaining:
                        warnings.add("context_truncated")
                        break
                    remaining -= len(lines[n-1])+1
                    block.append(lines[n-1])
                if block:
                    source["passages"].append(dict(start_line=first, end_line=first+len(block), lines=block,
                        protected={str(n): marks[n] for n in range(first, first+len(block)) if n in marks}))
        if recent and not any(source.get("changed_since_acceptance") for source in sources):
            warnings.add("no_identifiable_recent_edits")
        for item in results:
            if "source" in item and not any(
                span["start_line"] <= item["start_line"] and span["end_line"] >= item["end_line"]
                for src in sources if src["source"] == item["source"] for span in src["passages"]
            ):
                item["status"] = "needs_review"
        return {"sources": sources, "targets": results, "warnings": sorted(warnings),
                "usage": "Current source. Lines are 1-based, end exclusive. Preserve surrounding text, math, markers and pending edits. "
                         "Changed lines are candidates, not proof of authorship. Verify candidates and stale PDFs. Never guess missing ranges."}
    except (OSError, KeyError, TypeError, ValueError, AttributeError, RuntimeError) as exc:
        reason = str(exc) if type(exc) is ValueError and re.fullmatch("[a-z_]+", str(exc)) else "local_context_unavailable"
        return {"sources": [], "warnings": [reason]}


def for_note(root, entry):
    message = entry.get("message") or ""
    targets = feedback_of(message)
    recent = (entry.get("title") or "").startswith("Polish English:") and "\nPolish my recent edits." in message
    if (not targets and not recent) or not entry.get("document_id") or not entry.get("document_filename"):
        return None
    return context(root, entry["document_id"], filename=entry["document_filename"], targets=targets, recent=recent,
                   earlier="On screen: an earlier version" in message)
