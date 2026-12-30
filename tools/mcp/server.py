#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Tommaso Bendinelli
"""Expose the installed Thoughts command interface through local stdio MCP."""
from __future__ import annotations

import asyncio
import base64
import contextlib
import http.client
import ipaddress
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import threading
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path
from typing import Annotated, Literal

from mcp.server.fastmcp import FastMCP
from mcp.types import CallToolResult, ImageContent, TextContent, ToolAnnotations
from pydantic import BaseModel, ConfigDict, Field

# agent_notes.py is installed next to this file (the plugin's scripts directory).
sys.path.insert(0, str(Path(__file__).resolve().parent))
import agent_notes  # noqa: E402
import drawings  # noqa: E402
import edit_context  # noqa: E402
# conversation_identity.py too: shared with the prompt hook (tools/hooks/thoughts_card_link.py).
from conversation_identity import (  # noqa: E402
    PROMPT_READ_BYTES, ROLLOUT, SESSION, UUID, claude_home, claude_session_by_id, claude_transcript, codex_home,
    codex_rollout_exists, codex_thread_name, conversation_url, prompt_title, read_json, short_title)

# Background reply watcher (agent_notes.watch_loop) in a daemon thread: a blocking long-poll
# never holds up the event loop or the process exit; the stop event ends it at shutdown.
# Of all the MCP servers on this Mac only one syncs the notes folder at a time (the holder of
# its .sync.lock); in the others this thread only tries that lock, without any request.
_reply_watcher: dict = {"thread": None, "stop": threading.Event()}


def ensure_reply_watcher() -> None:
    """Keep phone replies coming into the folder while this process lives and a note there is < 24 h old:
    this process syncs the folder when no other one does, and takes over when the one that does ends."""
    thread = _reply_watcher["thread"]
    if (thread is not None and thread.is_alive()) or _reply_watcher["stop"].is_set():
        return
    root = agent_notes.notes_root()
    if not agent_notes.has_recent_note(root):
        return
    thread = threading.Thread(target=agent_notes.watch_loop, args=(_reply_watcher["stop"],), kwargs={"root": root},
                              daemon=True, name="agent-note-replies")
    _reply_watcher["thread"] = thread
    thread.start()


@contextlib.asynccontextmanager
async def lifespan(server):
    try:
        ensure_reply_watcher()
    except Exception as error:  # never break the stdio server; stderr only
        agent_notes.log(f"reply watcher not started: {error}")
    try:
        yield {}
    finally:
        _reply_watcher["stop"].set()


mcp = FastMCP(
    "Thoughts",
    lifespan=lifespan,
    instructions="Open local PDFs, manage pending proposals, create and inspect review cards, see what the user knows from their review cards, and start explicit Sync. "
    "List, add and change the user's to-dos with list_todos, add_todo and edit_todo, when they ask. "
    "Create Library projects with create_project and add PDFs to them with import_pdf; never write files under .thoughts/projects or a thoughts-project.json yourself, "
    "because a hand-made project is never created on the server and its PDFs are never uploaded. "
    "When the user tells you to apply or accept your proposals yourself, accept them with accept_proposals, quoting their words; "
    "otherwise the user decides each proposal in Thoughts. "
    "When the user refers to a drawing (\"my drawing\", \"what I drew\", \"check my latest drawing\") or pastes a Thoughts drawing link "
    "(…/app/#/drawing/<id>), call get_drawing before answering: its picture is the page as they saw it with their strokes on top, "
    "and the strokes are what they mean. "
    "To make a file a document of a Project (tick it in Manage documents) call add_document. "
    "To delete a document, or to take it out of a Project, call remove_document, and to publish or unpublish one set_document_published, "
    "only when the user asked for it in this conversation. To move a document to another Project, call move_document: it keeps the "
    "review cards, comments and history, and links to it are updated; never remove and add it instead, which deletes its review cards. "
    "Never delete, move or rename a Library document's files with shell commands, "
    "because the Project keeps declaring them and every Sync then fails. "
    "On Send to Agent, use get_note's edit_context directly. Otherwise use get_edit_context for a section or recent edits. "
    "Use confirmed ranges only. Preserve surrounding lines and skip feedback already addressed by a pending proposal. "
    "Ask for the passage if a recent edit cannot be attributed. "
    "Use create_proposal, create_proposals, revise_proposal or remove_proposal instead of hand-writing agentProposedEdit wrappers or editing the source. "
    "For several changes to one source, call create_proposals once with every range given in lines of the version you read. "
    "To revise several pending proposals in one source, use revise_proposals once with their IDs and the same source hash. "
    "To move a review card's marked passage (between its \\ReviewCardMaskStart/End or <!-- thoughts:v1:start/end review:... --> marker lines) "
    "elsewhere, e.g. when merging notes, never cut and paste it with two proposals: call move_review_card with start_line equal to end_line, "
    "which proposes removing it here and inserting it there as one decision for the user. "
    "To merge review cards into one card with several passages, when the user asks for it, call merge_review_cards once: "
    "never delete one card and edit another, or move markers with proposals. "
    "To add a review card on a Library PDF without editable source (an imported paper, slides), call create_pdf_review_card "
    "with the page and the answer's words or area; create_review_card needs a LaTeX or Markdown source. "
    "Generated files (a tex/generated/ path, or a first line starting with \"% Generated artifact\" or \"% Generated by \") "
    "cannot receive new or revised proposals (error_code generated_source): change their generator or its inputs instead. "
    "Links in proposed text must resolve as the PDF build resolves them, or the call fails with error_code invalid_link and writes nothing; "
    "each entry of links names the problem and, when the target exists elsewhere, the corrected command in suggestion. "
    "In LaTeX, \\PdfLink{pdfKey}{anchor}{text} finds the Library PDF pdfKey.pdf in any Project (pdfKey is its Library filename without .pdf), "
    "and every note defines \\PdfLink; an old \\CrossPdfLink{docs-<folder>/pdfKey}{anchor}{text} keeps working after the PDF moves to another Project; "
    "anchor is document-start or the name of a doc-anchor: annotation in that PDF. "
    "\\SourceLink{path}{label}{text} targets a selected document of the same folder and \\CrossSourceLink{docs-<folder>/path}{label}{text} one of another, "
    "where the destination defines \\SourceLabel{label} (Markdown: a heading with {#source-label:label}). "
    "In Markdown the same four links are relative paths: [text](other.md#source-label:label) (a .md, .markdown or .tex of the same folder; "
    "no fragment opens its start), [text](../../docs-<folder>/path.md#source-label:label) (a document of another folder), "
    "[text](pdfKey.pdf#anchor) (bare Library filename: a PDF of any Project; no fragment is document-start; "
    "an old [text](../../docs-<folder>/pdfKey.pdf#anchor) keeps working too); "
    "suggestions for Markdown sources are written as Markdown links. "
    "Other relative Markdown links and images must point to existing files in the folder. Links already in the replaced text are not checked. "
    "Proposal commands Sync first (skipped if a full proposal Sync succeeded in the last minute) and write nothing if that Sync leaves the sources unsynchronized "
    "(error_code sync_before_failed, e.g. a conflict); a failed PDF build does not block them and is reported in warnings (code pdf_build_failed), "
    "so a proposal can fix the build; "
    "after saving, Sync starts about one second after the last proposal. They never accept proposals. "
    "If the first Sync changed the source, the call fails as stale: reread the file and call again with a new request_id. "
    "Use a fresh UUID request_id for each intended change; retry an uncertain proposal call only with identical arguments and the same request_id. "
    "Sync acceptance is not completion; read the returned status_uri to check progress. "
    "Never retry a timed-out Sync start automatically: the app may already have accepted it. "
    "For grammar-only proofreading preserve meaning and terminology. No extra topic or learner lookup is needed. "
    "For substantive work calibrate to the user's knowledge: before explaining a concept, answering a technical question, or writing or editing a passage "
    "on a topic the user may have studied in their Thoughts Library, call knowledge_profile once for that topic (one call per topic, not per sentence). "
    "Then skip or compress what is solid, explain shaky and not-understood points carefully, treat not-yet-reviewed cards as read but untested, "
    "and mention a relevant card briefly when it helps. With few or no matching cards, the result also says what the user's cards show about them in general "
    "(its learner section and the end of its summary): connect new material to what they know well and find interesting. "
    "Use search_review_cards to look up specific cards. Both only read; never create, change or review cards because of what they return. "
    "When the user studies a review card with you and a picture would help (a diagram, a derivation, a sketch to annotate), "
    "send it to their phone with send_note (review_card_id from search_review_cards, list_review_cards or the user's \"Copy for agent\" text); "
    "then call get_note_reply to see what they drew on it. "
    "For a multi-part answer, give a useful first part immediately. Use send_note(preview=true) for just one part, inspect it, "
    "then publish_note(preview_id) before writing the next part. Do not batch previews or regenerate approved content. "
    "The user may reply after your turn ends: before you end a turn that sent a note, start thoughts-watch-replies as a background monitor "
    "(once per conversation; one line per reply or page), or the phone tells the user that no agent is listening for their reply. "
    "While you run, you answer the replies to your own notes and the pages of topics you own: get_note_reply and get_note claim the reply "
    "or page for this conversation (the first agent to claim it answers it, so nobody answers twice) and hand you the user's answering "
    "rules (the fixed part of their Mental Model; also note_rules); follow those rules whenever you answer a reply or page. A reply or "
    "page another agent covers is not yours "
    "to answer; the Thoughts reply agent on the server answers what no running agent covers, and after 10 minutes what a covering agent "
    "left unanswered. When the user makes this conversation responsible for a topic (documents, cards or a title tag such as "
    "[Reading group]), call own_topic; it lasts while thoughts-watch-replies runs here, and release_topic ends it. "
    "How to explain to the user (their own words, their words and notation, what loses them, how they draw) is in their Mental Model: "
    "read it once with mental_model before you explain something or write a note for them, and follow it. "
    "When a conversation starts working on a Thoughts Library Project (reading, explaining, studying or editing its documents), "
    "call link_conversation once for that Project with a short title, so the user finds this conversation under the Project's Agent conversations; "
    "Thoughts tools that change a Project's documents also link it automatically. "
    "When the user's message contains `Review card: <id>` (Thoughts' Copy for agent text), call link_conversation once with review_card=<id> "
    "so the conversation shows on that card.",
)


def cli_path() -> str:
    configured = os.environ.get("THOUGHTSCTL")
    if configured:
        return configured
    if sys.platform == "win32":
        # The release installer sets THOUGHTSCTL; tools/windows/build.ps1 installs into the Craft root.
        installed = os.path.join(os.environ.get("LOCALAPPDATA", ""), "Programs", "Thoughts", "bin", "thoughtsctl.exe")
        if os.path.exists(installed):
            return installed
        return shutil.which("thoughtsctl") or r"C:\CraftRoot\bin\thoughtsctl.exe"
    return "/Applications/Thoughts.app/Contents/MacOS/thoughtsctl"


# A console program started from an MCP host without a console would flash a
# window on Windows.
SUBPROCESS_OPTIONS = {"creationflags": subprocess.CREATE_NO_WINDOW} if sys.platform == "win32" else {}


# A proposal call may wait for the Sync before it (when Thoughts lacks a change the
# server holds), which usually takes under a minute but can take several. Keep this below the client's tool_timeout_sec.
PROPOSAL_SYNC_SECONDS = 480


async def command(*args: str, payload: dict | None = None, timeout: float = 25) -> dict:
    try:
        process = await asyncio.create_subprocess_exec(
            cli_path(), "--json", *args, stdin=asyncio.subprocess.PIPE if payload is not None else asyncio.subprocess.DEVNULL,
            stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE,
            # Marks a withdrawal as the agent's own decision (protocol/agent-proposals.md section 10).
            env={**os.environ, "THOUGHTS_REQUEST_ORIGIN": "mcp"}, **SUBPROCESS_OPTIONS
        )
    except OSError as error:
        raise RuntimeError(f"Cannot launch thoughtsctl: {error}") from error
    try:
        data = json.dumps(payload, ensure_ascii=False).encode("utf-8") if payload is not None else None
        stdout, stderr = await asyncio.wait_for(process.communicate(data), timeout=timeout)
    except asyncio.TimeoutError as error:
        process.kill()
        await process.communicate()
        raise RuntimeError("Thoughts did not respond in time; the action may already have started. Do not automatically retry Sync. Retry proposal or card creation calls only with identical arguments and the same request_id.") from error
    try:
        result = json.loads(stdout)
        if not isinstance(result, dict) or result.get("schema_version") != 1:
            raise ValueError("Unexpected command response")
    except (ValueError, UnicodeDecodeError) as error:
        detail = stderr.decode(errors="replace").strip()[:1000]
        raise RuntimeError(f"Thoughts command failed: {detail or 'invalid response'}") from error
    if process.returncode and not result.get("error_code"):
        result["error_code"] = "command_failed"
    return result


def tool_result(result: dict, is_error: bool | None = None, extra: list | None = None) -> CallToolResult:
    return CallToolResult(
        content=[TextContent(type="text", text=json.dumps(result, ensure_ascii=False)), *(extra or [])],
        structuredContent=result,
        isError=(bool(result.get("error_code")) or result.get("accepted") is False) if is_error is None else is_error,
    )


@mcp.tool(annotations=ToolAnnotations(title="Open document in Thoughts", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def open_document(
    document: Annotated[str, Field(min_length=1, description="Absolute local PDF path, or exact filename in the Thoughts Library, including .pdf.")],
    page: Annotated[int, Field(strict=True, ge=1, le=2147483647, description="One-based PDF page number, not a printed page label.")] = 1,
) -> CallToolResult:
    """Open a PDF at a specific page in the native Thoughts window, reusing an existing tab when possible.

    Returns the document path, actual page and page count after navigation.
    """
    if "\x00" in document or not document.lower().endswith(".pdf"):
        raise ValueError("Provide a PDF path or Library filename.")
    if not Path(document).is_absolute() and ("/" in document or "\\" in document or document.startswith("-")):
        raise ValueError("Use an absolute PDF path or a plain Library filename.")
    return linked(tool_result(await command("open", "--page", str(page), "--", document)), "open_document", {"document": document})


@mcp.tool(annotations=ToolAnnotations(title="Show agent notes in Thoughts", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def open_agent_notes(
    document: Annotated[str | None, Field(min_length=1, max_length=1024, description="Only this document's notes: its document_id, Library PDF filename, absolute PDF path, or document name.")] = None,
    project: Annotated[str | None, Field(min_length=1, max_length=1024, description="Only this Library project's notes (all its documents): its id or name, e.g. MethodsComparison.")] = None,
    note_id: Annotated[str | None, Field(min_length=1, max_length=128, description="Select this note (its note_id from send_note or list_notes).")] = None,
) -> CallToolResult:
    """Bring the Agent Notes window of the Thoughts app to the front, for the user to read notes there.

    With document or project (not both) it shows only those notes, older ones included; with note_id that
    note is selected. Use it instead of listing many notes in the chat when the user wants to look at them.
    Starts Thoughts if it is closed. Returns the filter applied (label, document_ids) and how many notes the
    window listed so far (loaded=false: the list is still arriving). Reading notes on the Mac marks them opened.
    """
    if document and project:
        raise ValueError("Give a document or a project, not both.")
    payload = {key: value for key, value in (("document", document), ("project", project), ("note_id", note_id)) if value}
    return tool_result(await command("open-agent-notes", payload=payload))


@mcp.tool(annotations=ToolAnnotations(title="Start Thoughts Sync", readOnlyHint=False, destructiveHint=False, idempotentHint=False, openWorldHint=True))
async def start_sync(
    target: Annotated[str | None, Field(description="Optional exact Library PDF filename; omit to Sync all documents.")] = None,
) -> CallToolResult:
    """Start the normal Thoughts Sync workflow, including configured source publication and synchronization.

    Returns immediately with an operation ID; accepted/queued/running does not mean completed.
    Read the returned status_uri to check completion or failure.
    """
    args = ["sync"]
    if target is not None:
        if not target or not target.lower().endswith(".pdf") or any(c in target for c in ("/", "\\", "\x00")) or target.startswith("-"):
            raise ValueError("target must be an exact Library PDF filename.")
        args += ["--target", target]
    result = await command(*args)
    if result.get("operation_id"):
        result["status_uri"] = f"thoughts://sync/{result['operation_id']}"
    return tool_result(result)


@mcp.resource("thoughts://sync/{operation_id}", mime_type="application/json")
async def sync_status(operation_id: str) -> str:
    """Read durable progress and completion of a previously started Thoughts Sync operation."""
    if not operation_id or len(operation_id) > 200 or any(c not in "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_" for c in operation_id):
        raise ValueError("Invalid Sync operation ID.")
    return json.dumps(await command("status", "--", operation_id), ensure_ascii=False)


Source = Annotated[str, Field(min_length=1, description="Existing .tex, .md, or .markdown source path, absolute or relative to the Thoughts documentation workspace.")]
SourceHash = Annotated[str, Field(pattern=r"^[0-9a-f]{64}$", description="SHA-256 of the exact current UTF-8 source bytes; stale source versions are rejected.")]
Replacement = Annotated[str, Field(max_length=1000000, description="Proposed source text only, without a proposal wrapper. Empty text proposes deletion. Preserve intentional newlines and write one prose sentence per physical line.")]
Explanation = Annotated[str, Field(min_length=1, max_length=100000, description="Plain-text reason for the change; Thoughts stores it with the proposal and records the conversation identity.")]
Conversation = Annotated[str, Field(pattern=r"^[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}$", description="Current agent conversation UUID (Codex or Claude), recorded in the proposal metadata.")]
RequestId = Annotated[str, Field(pattern=r"^[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}$", description="Fresh UUID for this operation. Preserve it and all arguments when retrying an uncertain call; use a new UUID for a different intended edit.")]
LineBoundary = Annotated[int, Field(strict=True, ge=1, le=2147483647)]


# ---------------------------------------------------------------- agent conversations
# The conversation running this MCP, linked to the Projects it works on (thoughts-server
# protocol/agent-conversations.md). Automatic links never change or delay a tool's result.

AUTO_LINK_SECONDS = 600
_auto_links: dict[tuple, float] = {}
_link_tasks: set = set()
_claude_session: dict = {}


def parent_pid(pid: int) -> int | None:
    if sys.platform == "win32":
        return None
    with contextlib.suppress(OSError, ValueError, subprocess.SubprocessError):
        output = subprocess.run(["ps", "-o", "ppid=", "-p", str(pid)], capture_output=True, text=True, timeout=5).stdout.strip()
        return int(output) if output else None
    return None


def claude_session_by_process() -> dict | None:
    """The sessions/<pid>.json of the Claude Code process that started this MCP (its parent or an ancestor)."""
    sessions = claude_home() / "sessions"
    cached = _claude_session.get("path")
    if cached:
        # Re-read: the link and the name appear after the session started.
        record = read_json(cached)
        if record and record.get("sessionId") == _claude_session.get("session_id"):
            return record
        _claude_session.clear()
    pid = os.getppid()
    for _ in range(4):
        if not pid or pid <= 1:
            break
        path = sessions / f"{pid}.json"
        record = read_json(path)
        if record and isinstance(record.get("sessionId"), str) and UUID.fullmatch(record["sessionId"]):
            _claude_session.update(path=path, session_id=record["sessionId"])
            return record
        pid = parent_pid(pid)
    return None


def codex_thread_by_process() -> str | None:
    """The Codex thread of the parent codex process, only when exactly one rollout is open (never a guess)."""
    if sys.platform == "win32":
        return None
    ppid = os.getppid()
    with contextlib.suppress(OSError, subprocess.SubprocessError):
        name = subprocess.run(["ps", "-o", "comm=", "-p", str(ppid)], capture_output=True, text=True, timeout=5).stdout.strip()
        if "codex" not in Path(name).name.lower():
            return None
        output = subprocess.run(["lsof", "-a", "-p", str(ppid), "-Fn"], capture_output=True, text=True, timeout=10).stdout
        threads = {match.group(1) for line in output.splitlines() if line.startswith("n") and (match := ROLLOUT.search(line))}
        return threads.pop() if len(threads) == 1 else None
    return None


def first_prompt(path: Path | None) -> str:
    """The first line of the first real user prompt of a Claude transcript (read <= 512 KiB)."""
    if path is None:
        return ""
    with contextlib.suppress(OSError):
        with path.open("rb") as file:
            data = file.read(PROMPT_READ_BYTES)
        for raw in data.decode("utf-8", errors="replace").splitlines():
            with contextlib.suppress(ValueError, AttributeError, TypeError):
                entry = json.loads(raw)
                if not isinstance(entry, dict) or entry.get("type") != "user":
                    continue
                content = (entry.get("message") or {}).get("content")
                texts = [content] if isinstance(content, str) else [
                    block.get("text") for block in content or [] if isinstance(block, dict) and block.get("type") == "text" and isinstance(block.get("text"), str)]
                for text in texts:
                    stripped = text.strip()
                    if not stripped or stripped.startswith("<") or stripped.startswith("Caveat:"):
                        continue
                    # The first line, or the user's own words around a review card's Copy for agent text.
                    if title := prompt_title(stripped):
                        return title
    return ""


def current_conversation(conversation_id: str | None = None) -> dict | None:
    """The conversation calling this MCP: {agent, conversation_id, conversation_url, session_name, title, title_source}, or None."""
    record = None
    if conversation_id:
        if not UUID.fullmatch(conversation_id):
            return None
        record = claude_session_by_id(conversation_id)
        if record is not None or claude_transcript(conversation_id):
            agent = "claude"
        elif codex_rollout_exists(conversation_id):
            agent = "codex"
        else:
            return None
    elif (record := claude_session_by_process()) is not None:
        agent, conversation_id = "claude", record["sessionId"]
    elif (thread := codex_thread_by_process()) is not None:
        agent, conversation_id = "codex", thread
    else:
        return None
    url = conversation_url(conversation_id) or ""
    if not url.startswith("https://claude.ai/" if agent == "claude" else "codex://"):
        url = ""
    session_name = record.get("name") if record and isinstance(record.get("name"), str) else ""
    title, source = "", "fallback"
    if agent == "claude" and session_name and record.get("nameSource") != "derived":
        title, source = session_name, "app"
    elif agent == "codex" and (name := codex_thread_name(conversation_id)):
        title, source = name, "app"
    elif agent == "claude" and (prompt := first_prompt(claude_transcript(conversation_id, record.get("cwd") if record else None))):
        title, source = prompt, "prompt"
    if not title:
        title = session_name or f"{'Codex' if agent == 'codex' else 'Claude'} conversation {conversation_id[:8]}"
        source = "fallback"
    return {"agent": agent, "conversation_id": conversation_id, "conversation_url": url, "session_name": session_name[:100],
            "title": short_title(title, 200), "title_source": source}


def link_request(conversation: dict, target: dict, linked_by: str, tool: str, title: str | None = None) -> dict:
    payload = {**target, **conversation, "linked_by": linked_by, "tool": tool}
    if "review_card_id" in target:
        # The card's own entry (card-agent-conversations spec section 3.2): how it is first made.
        payload["card_linked_by"] = "agent" if linked_by == "agent" else "tool"
    if title is not None:
        payload.update(title=title, title_source="agent")
    return payload


async def auto_link(tool: str, target: dict, conversation_id: str | None = None, fallback: dict | None = None) -> None:
    """Link this conversation to the Project of @p target after a successful tool call; never raises.

    A review card target also links the card. @p fallback is the target used when the app does
    not know the card (yet): the Project is linked all the same.
    """
    try:
        conversation = await asyncio.to_thread(current_conversation, conversation_id)
        if conversation is None:
            return
        kind, value = next(iter(target.items()))
        key = (conversation["agent"], conversation["conversation_id"], kind, value)
        now = asyncio.get_running_loop().time()
        if now - _auto_links.get(key, float("-inf")) < AUTO_LINK_SECONDS:
            return
        _auto_links[key] = now
        result = await command("link-conversation", payload=link_request(conversation, target, "tool", tool), timeout=15)
        if result.get("error_code") == "card_not_found" and fallback:
            result = await command("link-conversation", payload=link_request(conversation, fallback, "tool", tool), timeout=15)
        if not result.get("accepted"):
            print(f"thoughts MCP: conversation not linked: {result.get('error_code')}: {result.get('message')}", file=sys.stderr)
    except Exception as error:  # an automatic link must never fail the tool
        print(f"thoughts MCP: conversation not linked: {error}", file=sys.stderr)


def linked(result: CallToolResult, tool: str, target: dict, conversation_id: str | None = None, fallback: dict | None = None) -> CallToolResult:
    """Schedule the automatic link of a successful @p result and return it unchanged."""
    if not result.isError and all(target.values()):
        with contextlib.suppress(RuntimeError):
            task = asyncio.get_running_loop().create_task(auto_link(tool, target, conversation_id, fallback))
            _link_tasks.add(task)
            task.add_done_callback(_link_tasks.discard)
    return result


def card_target(card_id: object) -> dict | None:
    """The review card target of an automatic link, for a card id the app reported or was given."""
    return {"review_card_id": card_id.lower()} if isinstance(card_id, str) and UUID.fullmatch(card_id.lower()) else None


@mcp.tool(annotations=ToolAnnotations(title="Link this conversation to a Thoughts Project", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def link_conversation(
    project: Annotated[str | None, Field(max_length=2000, description="Project name (case-insensitive) or id.")] = None,
    source: Annotated[str | None, Field(max_length=4096, description="Or a source path of the Project (absolute, or relative to the Library).")] = None,
    document: Annotated[str | None, Field(max_length=4096, description="Or a Library PDF filename of the Project.")] = None,
    review_card: Annotated[str | None, Field(pattern=r"^[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}$", description="Or a review card id (the \"Review card:\" line of the user's Copy for agent text): links the card and its Project.")] = None,
    title: Annotated[str | None, Field(max_length=200, description="Short description of what this conversation does for the Project.")] = None,
    conversation_id: Annotated[str | None, Field(pattern=r"^[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}$", description="Your current conversation UUID. Codex agents should pass it; Claude agents may omit it.")] = None,
) -> CallToolResult:
    """List this conversation under a Project's Agent conversations in Thoughts, where the user opens it again.

    Give exactly one of project, source, document or review_card. Call it once when you start reading,
    explaining, studying or editing a Project's documents; tools that change documents link
    automatically. With review_card the conversation also shows on that review card (its newest
    conversation above the card's buttons, all of them in its menu): call it once when the user's
    message contains "Review card: <id>". A title replaces the automatic one (the app's or the first prompt's).
    Returns link_id, project_id, project_name, written (false when nothing changed), title and
    conversation_url ("" when this conversation has no link, e.g. a Claude session without
    Remote Control), and for review_card review_card_id and card_written. Errors:
    unknown_conversation (pass conversation_id), project_not_found, ambiguous_project,
    not_in_library, card_not_found.
    """
    targets = {k: v for k, v in dict(project=project, source=source, document=document, review_card_id=review_card.lower() if review_card else review_card).items()
               if v is not None}
    if len(targets) != 1 or not next(iter(targets.values())).strip():
        raise ValueError("Give exactly one of project, source, document or review_card.")
    conversation = await asyncio.to_thread(current_conversation, conversation_id)
    if conversation is None:
        return tool_result({"schema_version": 1, "accepted": False, "error_code": "unknown_conversation",
                            "message": "Pass conversation_id (your current Claude or Codex conversation UUID)."})
    text = " ".join(title.split()) if title is not None else None
    return tool_result(await command("link-conversation", payload=link_request(conversation, targets, "agent", "link_conversation", text or None), timeout=30))


async def proposal_command(name: str, payload: dict) -> dict:
    if name in ("create-proposal", "create-proposals") and (url := conversation_url(payload["conversation_id"])):
        payload = {**payload, "conversation_url": url}
    return await command(name, "--timeout", str(PROPOSAL_SYNC_SECONDS), payload=payload, timeout=PROPOSAL_SYNC_SECONDS + 30)


@mcp.tool(annotations=ToolAnnotations(title="Create proposal in Thoughts", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def create_proposal(
    source: Source,
    expected_source_sha256: SourceHash,
    start_line: Annotated[LineBoundary, Field(description="One-based first line of the selected source range.")],
    end_line: Annotated[LineBoundary, Field(description="One-based exclusive end line. Equal start/end inserts before that line; select through the EOF boundary to replace the last line.")],
    replacement: Replacement,
    explanation: Explanation,
    conversation_id: Conversation,
    request_id: RequestId,
) -> CallToolResult:
    """Create a pending edit, addition or deletion, capturing the exact selected original text.

    Thoughts generates the stable proposal ID and actual UTC creation timestamp,
    validates the wrapper, prevents overlap/nesting and checks ID uniqueness across Sync-managed Library sources.
    Stores conversation_id in creation metadata, separately from the explanation, with a
    link that reopens this conversation when Thoughts can find one (a Claude Code Remote
    Control session or a Codex thread).
    Returns the captured original, proposed text, proposal ID and new source hash.
    Writes at once when Thoughts already has every change the server holds
    (sync_before="skipped_current") or a full proposal Sync succeeded in the last minute;
    otherwise runs a Sync first and writes nothing if that Sync leaves the sources
    unsynchronized (sync_before_failed). A failed PDF build
    does not block it: warnings lists it (code pdf_build_failed, the build error in message),
    so a proposal can fix the build. Afterwards Sync starts about one second after the last
    proposal (sync_after="scheduled"). Never accepts the proposal.
    Generated files cannot receive proposals: a path with a tex/generated/ segment, or a
    first non-empty line starting with "% Generated artifact" or "% Generated by "
    (Markdown: "<!-- Generated artifact" or "<!-- Generated by "). Such calls fail with
    error_code generated_source; change the generator or its inputs instead.
    Every link the replacement adds (\\PdfLink, \\CrossPdfLink, \\SourceLink, \\CrossSourceLink,
    relative Markdown links) is checked against the Library as the build resolves it: a PDF
    that some Project selects (\\PdfLink{pdfKey}{anchor}{text} finds it in any Project), its
    anchor, the source document and its Source label.
    In Markdown the document links are relative paths: other.md#source-label:label (same
    folder), ../../docs-<folder>/path.md#source-label:label (another folder) and pdfKey.pdf#anchor
    (bare Library filename: a PDF of any Project); no fragment = document start.
    Never link a Library document by the Thoughts server's web page for it
    (\\href{https://<server>/open/document/<id>?page=N}{text} or the Markdown link to it): it opens
    a browser, so it is refused (reason server_page_link) with the Thoughts link in suggestion.
    \\SourceLink / \\CrossSourceLink take the label document-start for a note's start.
    A link that would not resolve fails the call with error_code invalid_link; links lists each
    one with reason, message and, when known, suggestion (e.g. the \\PdfLink with the PDF's
    Library filename). Nothing is written; fix the text and call again with a new request_id.
    """
    return linked(tool_result(await proposal_command("create-proposal", payload=dict(
        source=source, expected_source_sha256=expected_source_sha256, start_line=start_line, end_line=end_line,
        replacement=replacement, explanation=explanation, conversation_id=conversation_id, request_id=request_id))),
        "create_proposal", {"source": source}, conversation_id)


class ProposalEdit(BaseModel):
    model_config = ConfigDict(extra="forbid")
    start_line: Annotated[LineBoundary, Field(description="One-based first line, in the source version given by expected_source_sha256.")]
    end_line: Annotated[LineBoundary, Field(description="One-based exclusive end line in that same version. Equal start/end inserts before that line.")]
    replacement: Replacement
    explanation: Explanation


@mcp.tool(annotations=ToolAnnotations(title="Create several proposals in Thoughts", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def create_proposals(
    source: Source,
    expected_source_sha256: SourceHash,
    proposals: Annotated[list[ProposalEdit], Field(min_length=1, max_length=500, description="Edits in any order. Every range refers to the same source version, so do not adjust line numbers for earlier edits. Ranges may touch but not overlap, and at most one insertion per boundary.")],
    conversation_id: Conversation,
    request_id: RequestId,
) -> CallToolResult:
    """Create several pending proposals in one source at once, all against the version you read.

    Writes all of them in one transaction or none. Each proposal gets its own ID and can be
    accepted or rejected separately. Returns the proposals in request order and the new source
    hash. Syncs before and after like create_proposal. Never accepts a proposal.
    Generated files (tex/generated/ or the generated-artifact header) cannot receive
    proposals, as for create_proposal. Links are checked as for create_proposal; with
    error_code invalid_link each entry of links carries the proposal_index it belongs to.
    """
    return linked(tool_result(await proposal_command("create-proposals", payload=dict(
        source=source, expected_source_sha256=expected_source_sha256, proposals=[p.model_dump() for p in proposals],
        conversation_id=conversation_id, request_id=request_id))), "create_proposals", {"source": source}, conversation_id)


@mcp.tool(annotations=ToolAnnotations(title="Revise proposal in Thoughts", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def revise_proposal(
    source: Source,
    expected_source_sha256: SourceHash,
    proposal_id: Annotated[str, Field(pattern=r"^[a-z0-9][a-z0-9._:-]{0,127}$", description="Stable ID of the pending proposal to revise.")],
    replacement: Replacement,
    explanation: Explanation,
    conversation_id: Conversation,
    request_id: RequestId,
) -> CallToolResult:
    """Change a pending proposal's proposed text and explanation, preserving its original text, ID and timestamp exactly.

    The original conversation metadata is preserved; conversation_id identifies this
    revision in the history receipt.
    Provide the complete desired replacement and explanation. This edits the proposal,
    not the accepted original text. Stale versions, missing proposals and nesting fail
    without changing source. Existing creation metadata must be present.
    Returns the new source hash and updated proposal. Syncs before and after like
    create_proposal; does not accept it. Proposals in generated files (tex/generated/ or
    the generated-artifact header) cannot be revised, only removed. Links the new replacement
    adds relative to the proposal's original text are checked as for create_proposal
    (error_code invalid_link).
    """
    return linked(tool_result(await proposal_command("revise-proposal", payload=dict(
        source=source, expected_source_sha256=expected_source_sha256, proposal_id=proposal_id,
        replacement=replacement, explanation=explanation, conversation_id=conversation_id, request_id=request_id))),
        "revise_proposal", {"source": source}, conversation_id)


class ProposalRevision(BaseModel):
    model_config = ConfigDict(extra="forbid")
    proposal_id: Annotated[str, Field(pattern=r"^[a-z0-9][a-z0-9._:-]{0,127}$")]
    replacement: Replacement
    explanation: Explanation


@mcp.tool(annotations=ToolAnnotations(title="Revise several proposals in Thoughts", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def revise_proposals(
    source: Source,
    expected_source_sha256: SourceHash,
    proposals: Annotated[list[ProposalRevision], Field(min_length=1, max_length=500)],
    conversation_id: Conversation,
    request_id: RequestId,
) -> CallToolResult:
    """Revise several pending proposals in one source in one transaction, preserving each ID,
    original text, creation time and creation conversation. Provide each ID once with the entire
    proposed replacement and explanation. All revisions use the same source hash and sync check.
    Returns proposals in request order. A stale source, invalid_link or invalid revision leaves
    the whole file unchanged. Generated files (tex/generated/ or the generated-artifact header)
    cannot be revised. This never accepts proposals.
    """
    return linked(tool_result(await proposal_command("revise-proposals", payload=dict(
        source=source, expected_source_sha256=expected_source_sha256, proposals=[p.model_dump() for p in proposals],
        conversation_id=conversation_id, request_id=request_id))), "revise_proposals", {"source": source}, conversation_id)


@mcp.tool(annotations=ToolAnnotations(title="Remove proposal in Thoughts", readOnlyHint=False, destructiveHint=True, idempotentHint=True, openWorldHint=False))
async def remove_proposal(
    source: Source,
    expected_source_sha256: SourceHash,
    proposal_id: Annotated[str, Field(pattern=r"^[a-z0-9][a-z0-9._:-]{0,127}$", description="Stable ID of the pending proposal to withdraw.")],
    explanation: Explanation,
    conversation_id: Conversation,
    request_id: RequestId,
) -> CallToolResult:
    """Withdraw a pending proposal, remove its wrapper and restore its captured original text.

    An addition is removed entirely; replacements and deletions restore their original text.
    Preserves other proposals. The next Sync records the proposal as withdrawn by the agent,
    distinct from a user rejection. Requires the exact current source SHA-256.
    Retry uncertain results only with identical arguments and the same request_id.
    Syncs before and after like create_proposal; does not accept proposals.
    """
    return linked(tool_result(await proposal_command("remove-proposal", payload=dict(
        source=source, expected_source_sha256=expected_source_sha256, proposal_id=proposal_id,
        explanation=explanation, conversation_id=conversation_id, request_id=request_id))),
        "remove_proposal", {"source": source}, conversation_id)


@mcp.tool(annotations=ToolAnnotations(title="Create review card in Thoughts", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def create_review_card(
    source: Source,
    expected_source_sha256: SourceHash,
    start_line: Annotated[LineBoundary, Field(description="One-based first complete source line of the answer.")],
    end_line: Annotated[LineBoundary, Field(description="Exclusive end line of the continuous answer range.")],
    question: Annotated[str, Field(min_length=1, max_length=500)],
    due_at: Annotated[str, Field(description="First review time as ISO 8601 with a timezone, for example 2026-10-01T09:00:00+02:00.")],
    request_id: RequestId,
    kind: Annotated[Literal["knowledge", "project"] | None, Field(description="knowledge: material the user studies (spaced repetition). project: about work the user is writing or building; it comes back at least once a week and at once when its passage changes. Leave it out to follow the card's Project (knowledge unless the Project is set to project cards).")] = None,
) -> CallToolResult:
    """Create an approved local card and its source markers together from an explicit selection.

    For a PDF without editable source (an imported paper, slides) use create_pdf_review_card instead.
    Requires a source registered to exactly one Library document and complete visible blocks.
    The card appears immediately with its saved due time and verified source link.
    PDF placement remains pending until an explicitly requested Sync and successful build.
    The answer's review_kind says which kind the card has (knowledge or project) and review_kind_source
    where that comes from (card: the kind given here; project: its Project's; default: no Project holds it).
    Does not start Sync, publish sources, rebuild PDFs, or change the answer text.
    Retry an uncertain call only with identical arguments and the same request_id.
    """
    payload = dict(source=source, expected_source_sha256=expected_source_sha256, start_line=start_line,
                   end_line=end_line, question=question, due_at=due_at, request_id=request_id)
    if kind is not None:
        payload["kind"] = kind
    result = tool_result(await command("create-review-card", payload=payload))
    # The new card and its Project (the Project alone if the card cannot be found).
    card = card_target((result.structuredContent or {}).get("card_id"))
    return linked(result, "create_review_card", card or {"source": source}, fallback={"source": source} if card else None)


@mcp.tool(annotations=ToolAnnotations(title="Create review card on a Library PDF in Thoughts", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def create_pdf_review_card(
    document: Annotated[str, Field(min_length=1, max_length=255, description="The Library PDF's exact filename (as in the Library's current_pdfs folder), e.g. attention-paper.pdf (.pdf may be left out).")],
    page: Annotated[int, Field(strict=True, ge=1, le=100000, description="One-based PDF page number of the answer, not a printed page label.")],
    question: Annotated[str, Field(min_length=1, max_length=500)],
    due_at: Annotated[str, Field(description="First review time as ISO 8601 with a timezone, for example 2026-10-01T09:00:00+02:00; the current time makes it due at once.")],
    request_id: RequestId,
    text: Annotated[str | None, Field(min_length=1, max_length=4000, description="The answer as words of that page, as the page prints them (case, spacing and words broken at a line end do not matter); they must occur once on the page. The card hides the box around them, one box per column they run through.")] = None,
    rect: Annotated[list[float] | None, Field(min_length=4, max_length=4, description="Or the answer area [x0, y0, x1, y1] as fractions of the page width and height (0 to 1, 0, 0 is the top left), e.g. around a figure, table or equation.")] = None,
    kind: Annotated[Literal["knowledge", "project"] | None, Field(description="knowledge: material the user studies (spaced repetition). project: about work the user is writing or building; it comes back at least once a week. Leave it out to follow the card's Project (knowledge unless the Project is set to project cards).")] = None,
) -> CallToolResult:
    """Create a review card on an area of a Library PDF, the card Add Review Card makes on a PDF selection in the app.

    Use it for PDFs without editable source, such as an imported paper or slides: the card is that PDF area.
    For a passage of a LaTeX or Markdown source you can read, use create_review_card with its lines instead.
    On a PDF built from a source the passage is marked in the source as in the app; when it cannot be linked
    the call fails with not_linkable (then use create_review_card).
    Give text (prose: quote enough words to occur once on the page) or rect (a figure, table or equation),
    not both; with neither the card covers the page's text.
    Returns card_id, document, page, regions ([{page, rect}]), due_at, source_link_state (pdf_without_source;
    linked, with source; or pending_server_link: the server links it at the next Sync), review_kind and
    review_kind_source. The card shows in Thoughts at once; the next Sync takes it to the other devices.
    Errors: document_not_found (give the exact Library filename), not_in_library (Sync, then retry),
    invalid_page, text_not_found, ambiguous_text (quote a longer passage), duplicate_area (a card already
    covers it), not_linkable, request_conflict, invalid_request, app_update_required.
    Does not start Sync. Retry an uncertain call only with identical arguments and the same request_id.
    """
    if text is not None and rect is not None:
        return tool_result({"schema_version": 1, "accepted": False, "terminal": True, "error_code": "invalid_request",
                            "message": "Give text or rect, not both."})
    payload = dict(document=document, page=page, question=question, due_at=due_at, request_id=request_id)
    if text is not None:
        payload["text"] = text
    if rect is not None:
        payload["rect"] = rect
    if kind is not None:
        payload["kind"] = kind
    try:
        result = tool_result(await command("create-pdf-review-card", payload=payload))
    except RuntimeError as error:
        # A Thoughts build without the command answers with its usage line.
        if "usage: thoughtsctl" not in str(error):
            raise
        return tool_result({"schema_version": 1, "accepted": False, "terminal": True, "error_code": "app_update_required",
                            "message": "This Thoughts build cannot add review cards on a PDF yet; the user needs to install a newer build (Help › Check for Updates)."})
    card = card_target((result.structuredContent or {}).get("card_id"))
    return linked(result, "create_pdf_review_card", card or {"document": document}, fallback={"document": document} if card else None)


@mcp.tool(annotations=ToolAnnotations(title="Move review card in Thoughts", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def move_review_card(
    card_id: Annotated[str, Field(pattern=r"^[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}$", description="Card to move (card_id from list_review_cards or search_review_cards).")],
    source: Source,
    expected_source_sha256: SourceHash,
    start_line: Annotated[LineBoundary, Field(description="PDF-only card: one-based first complete source line of the new answer. Linked card: the line before which its marked passage is inserted (equal to end_line).")],
    end_line: Annotated[LineBoundary, Field(description="PDF-only card: exclusive end line of the new answer range. Linked card: equal to start_line.")],
    request_id: RequestId,
    explanation: Annotated[str | None, Field(min_length=1, max_length=100000, description="Linked card only: why the passage moves, shown with both proposals.")] = None,
    conversation_id: Annotated[str | None, Field(pattern=r"^[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}$", description="Linked card only: current agent conversation UUID, recorded in both proposals.")] = None,
) -> CallToolResult:
    """Move a review card into another place of the Library; it keeps its ID, question, review history and schedule.

    PDF-only card (e.g. on an imported paper or a course's slides; start_line < end_line): its answer becomes
    the selected source range of a source document of any Project, marked like create_review_card, at once.
    PDF placement remains pending until an explicitly requested Sync and successful build.

    Card linked to source markers (start_line == end_line, explanation and conversation_id required): its
    marked passage, markers included, moves before that line of `source`, which may be the same source,
    another source of the same folder or a source of another folder or Project (same format: LaTeX to
    LaTeX, Markdown to Markdown). Nothing moves yet: Thoughts writes two linked pending proposals, one
    removing the passage where it is and one inserting it there, and the user accepts or rejects them as
    one (deciding either decides both; remove_proposal on either withdraws both; they cannot be revised).
    Choose a line between complete paragraphs or blocks of the document body; the call fails with
    invalid_destination if the markers would not read back there after acceptance, and with invalid_link if
    a link in the passage would not resolve from its new place (propose a fix of those links first).
    A passage that intersects a pending proposal cannot move (proposal_overlap). Other cards inside the
    passage move with it (also_moved_card_ids). Needs an updated Thoughts server (server_unsupported).
    Syncs before and after like create_proposal; never accepts.
    Retry an uncertain call only with identical arguments and the same request_id.
    """
    card = card_target(card_id)
    if start_line == end_line:
        if explanation is None or conversation_id is None:
            return tool_result({"accepted": False, "terminal": True, "error_code": "invalid_request",
                                "message": "Moving a linked card needs explanation and conversation_id."})
        payload = dict(card_id=card_id, source=source, expected_source_sha256=expected_source_sha256, line=start_line,
                       explanation=explanation, conversation_id=conversation_id, request_id=request_id)
        if url := conversation_url(conversation_id):
            payload["conversation_url"] = url
        result = tool_result(await command("move-card-passage", "--timeout", str(PROPOSAL_SYNC_SECONDS), payload=payload,
                                           timeout=PROPOSAL_SYNC_SECONDS + 30))
        return linked(result, "move_review_card", card or {"source": source}, conversation_id,
                      fallback={"source": source} if card else None)
    result = tool_result(await command("move-review-card", payload=dict(
        card_id=card_id, source=source, expected_source_sha256=expected_source_sha256,
        start_line=start_line, end_line=end_line, request_id=request_id)))
    return linked(result, "move_review_card", card or {"source": source}, fallback={"source": source} if card else None)


CardId = Annotated[str, Field(pattern=r"^[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}$")]


@mcp.tool(annotations=ToolAnnotations(title="Merge review cards in Thoughts", readOnlyHint=False, destructiveHint=True, idempotentHint=True, openWorldHint=False))
async def merge_review_cards(
    card_ids: Annotated[list[CardId], Field(min_length=2, max_length=20, description="The cards to merge (card_id from list_review_cards or search_review_cards): two or more cards of one document whose passages are marked in `source`.")],
    source: Source,
    expected_source_sha256: SourceHash,
    request_id: RequestId,
    keep_card_id: Annotated[CardId | None, Field(description="The card that stays, with its ID, schedule and review history; one of card_ids. Default: the one with the most reviews.")] = None,
    question: Annotated[str | None, Field(min_length=1, max_length=500, description="The merged card's question. Default: the cards' questions joined in reading order.")] = None,
) -> CallToolResult:
    """Merge two or more review cards into one, as Merge cards… in the Thoughts app does.

    The kept card keeps its ID, schedule and review history, takes `question`, and gets every card's
    marked passage as its own answer area, in reading order; text between the passages (figures,
    other paragraphs) stays out of the card. The other cards are deleted with their markers and
    history. It is one change, made at once: no proposals and nothing for the user to accept piece by
    piece; never merge cards with a deletion and an edit, or with proposals that move markers. Use it
    only when the user asked for these cards to be merged. The next Sync carries the whole merge; PDF
    placement follows the next build. Does not start Sync.
    Returns kept_card_id, deleted_card_ids, card_order (reading order), question, passages and the
    source's new source_sha256. Errors: merge_refused with the reason (cards of several documents or
    source files, a PDF-only card, cards on different PDF versions, a source with edits the server does
    not have yet: start_sync, then retry with a new request_id), card_unavailable, source_conflict
    (reread the source), invalid_source, busy (a Sync is running: retry the identical request),
    request_conflict, app_update_required.
    Retry an uncertain call only with identical arguments and the same request_id.
    """
    payload = dict(card_ids=card_ids, source=source, expected_source_sha256=expected_source_sha256, request_id=request_id)
    if keep_card_id is not None:
        payload["keep_card_id"] = keep_card_id
    if question is not None:
        payload["question"] = question
    try:
        result = tool_result(await command("merge-review-cards", payload=payload))
    except RuntimeError as error:
        # A Thoughts build without the command answers with its usage line.
        if "usage: thoughtsctl" not in str(error):
            raise
        return tool_result({"schema_version": 1, "accepted": False, "terminal": True, "error_code": "app_update_required",
                            "message": "This Thoughts build cannot merge review cards yet; the user needs to install a newer build."})
    card = card_target((result.structuredContent or {}).get("kept_card_id"))
    return linked(result, "merge_review_cards", card or {"source": source}, fallback={"source": source} if card else None)


@mcp.tool(annotations=ToolAnnotations(title="Create project in Thoughts", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def create_project(
    name: Annotated[str, Field(min_length=1, max_length=200, description="Project name shown in the Library; must differ (case-insensitive) from every existing project.")],
    request_id: RequestId,
) -> CallToolResult:
    """Create an empty Library project, exactly as Add project in the Library does.

    Add its PDFs with import_pdf. Never create a project by writing .thoughts/projects or a thoughts-project.json
    yourself: the server never creates such a project and never receives its PDFs, so its builds fail.
    Fails with error_code project_exists when a project of that name already exists.
    The project reaches the server and other devices with the next Sync (start_sync).
    Retry an uncertain call only with identical arguments and the same request_id.
    """
    result = tool_result(await command("create-project", payload=dict(name=name, request_id=request_id)))
    return linked(result, "create_project", {"project": (result.structuredContent or {}).get("project_id")})


DOCUMENT_TOOLS_UPDATE = ("This Thoughts build is too old for this tool; the user needs a newer "
                         "Thoughts (Help › Check for Updates). "
                         "Do not change the files or a thoughts-project.json instead.")


async def library_document_command(name: str, payload: dict, timeout: float = 25) -> CallToolResult:
    try:
        return tool_result(await command(name, payload=payload, timeout=timeout))
    except RuntimeError as error:
        # A Thoughts build without the command answers with its usage line.
        if "usage: thoughtsctl" not in str(error):
            raise
        return tool_result({"schema_version": 1, "accepted": False, "terminal": True, "error_code": "app_update_required",
                            "message": DOCUMENT_TOOLS_UPDATE})


@mcp.tool(annotations=ToolAnnotations(title="Remove a document from a Thoughts project", readOnlyHint=False, destructiveHint=True, idempotentHint=True, openWorldHint=False))
async def remove_document(
    project: Annotated[str, Field(min_length=1, max_length=512, description="The Library Project: its name or id.")],
    document: Annotated[str, Field(min_length=1, max_length=1024, description="The document: its name in the Library, its source file (its path in the Library, or only the file name when that is unique), or its PDF filename.")],
    user_request: Annotated[str, Field(min_length=3, max_length=1000, description="The user's own words in this conversation that ask to remove or delete this document, quoted exactly.")],
    confirm: Annotated[bool, Field(description="False first: nothing changes and the answer says what removing takes with it. True only after the user confirmed exactly that.")] = False,
    delete_file: Annotated[bool, Field(description="Also move the document's source file (.tex or .md) to the Trash, after the Project stops declaring it. Only when the user asked to delete the file itself, not only to take the document out of the Project.")] = False,
) -> CallToolResult:
    """Remove a document from a Library Project, exactly as the Library's Remove… does.

    Use it only when the user explicitly asked, in this conversation, to remove or delete this document.
    Never delete, move or rename a Library document's files with shell commands (rm, mv, git rm) or by editing a
    thoughts-project.json instead: the Project keeps declaring the file, and every Sync then fails on a document
    without its source.
    Removing deletes the document's review cards for good and removes its comments; Unpublish
    (set_document_published with published false) keeps both and only stops building it. The first call
    (confirm false) changes nothing and says how many review cards would go: tell the user exactly that, and call
    again with confirm true only after they confirm. An imported PDF leaves the Library with Remove itself;
    delete_file is for source documents. Errors: project_not_found, document_not_found (lists the Project's
    documents), ambiguous_document, invalid_request, app_update_required.
    The change reaches the server and the other devices with the next Sync (start_sync).
    """
    return await library_document_command("remove-document", dict(project=project, document=document, confirm=confirm,
                                                                     delete_file=delete_file, user_request=user_request))


@mcp.tool(annotations=ToolAnnotations(title="Move a document to another Thoughts project", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def move_document(
    project: Annotated[str, Field(min_length=1, max_length=512, description="The Library Project the document is in now: its name or id.")],
    document: Annotated[str, Field(min_length=1, max_length=1024, description="The document: its name in the Library, its source file (its path in the Library, or only the file name when that is unique), or its PDF filename.")],
    destination: Annotated[str, Field(min_length=1, max_length=512, description="The Library Project it moves to: its name or id. It must exist (create_project makes one).")],
    user_request: Annotated[str, Field(min_length=3, max_length=1000, description="The user's own words in this conversation that ask to move this document, quoted exactly.")],
    confirm: Annotated[bool, Field(description="False first: nothing changes and the answer says what the move does. True moves it.")] = False,
    plan_digest: Annotated[str | None, Field(min_length=1, max_length=200, description="With confirm true: the plan_digest of the preview you read. An imported PDF has none.")] = None,
    destination_path: Annotated[str | None, Field(min_length=1, max_length=1024, description="Only when the same path is taken (destination_exists): the path in the destination's folder, e.g. tex/source/notes_2.tex. Give it with both calls.")] = None,
) -> CallToolResult:
    """Move a document to another Library Project, exactly as the Library's Move to project… does.

    Use it when the user asked, in this conversation, to move this document. The document keeps its identity: its PDF,
    review cards, their history, comments and pending proposals move with it, the files it uses move or are copied, and
    links to it in other notes are updated. Moving it back undoes it. Never use remove_document and add_document, shell
    commands or a thoughts-project.json for a move: that deletes the review cards.
    The first call (confirm false) changes nothing and returns the plan: from, to, files, links_updated_in,
    definitions_added, definitions_that_differ, warnings and plan_digest. If the user already asked for exactly this move
    and warnings is empty, call again with confirm true and that plan_digest without asking again; otherwise tell the user
    the warnings first. An answer with state preview to a confirmed call means the plan changed: read it again.
    State queued: the move happens with the next Sync, so call start_sync and wait for it; a refused move changes nothing.
    Move several notes one after another, with a finished Sync after each (else error_code sync_first).
    Errors: project_not_found, document_not_found, ambiguous_document, already_there, not_movable, destination_exists
    (with suggested_path), sync_first, busy (a Sync is running: retry), plan_refused (the server's reason), timeout
    (nothing moved), library_change_failed, invalid_request, app_update_required.
    """
    payload = dict(project=project, document=document, destination=destination, user_request=user_request, confirm=confirm)
    if plan_digest:
        payload["plan_digest"] = plan_digest
    if destination_path:
        payload["destination_path"] = destination_path
    # The app answers once the server has planned the move, at the latest after 45 seconds.
    return await library_document_command("move-document", payload, timeout=60)


@mcp.tool(annotations=ToolAnnotations(title="Publish or unpublish a document of a Thoughts project", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def set_document_published(
    project: Annotated[str, Field(min_length=1, max_length=512, description="The Library Project: its name or id.")],
    document: Annotated[str, Field(min_length=1, max_length=1024, description="The document: its name in the Library, its source file, or its PDF filename.")],
    published: Annotated[bool, Field(description="True: build it again and offer its review cards for review. False: keep it in the Project but stop building it and stop offering its review cards (its cards and comments are kept).")],
    user_request: Annotated[str, Field(min_length=3, max_length=1000, description="The user's own words in this conversation that ask to publish or unpublish this document, quoted exactly.")],
) -> CallToolResult:
    """Publish or unpublish a document of a Library Project, exactly as the Library's Publish and Unpublish do.

    Use it only when the user explicitly asked, in this conversation, to publish, unpublish, hide or show this
    document. It is reversible and keeps the document's review cards and comments. Errors: project_not_found,
    document_not_found, ambiguous_document, invalid_request, app_update_required.
    The change reaches the server and the other devices with the next Sync (start_sync).
    """
    return await library_document_command("set-document-published", dict(project=project, document=document, published=published,
                                                                            user_request=user_request))


@mcp.tool(annotations=ToolAnnotations(title="Make a file a document of a Thoughts project", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def add_document(
    project: Annotated[str, Field(min_length=1, max_length=512, description="The Library Project: its name or id.")],
    source: Annotated[str, Field(min_length=3, max_length=1024, description="The file: its path in the Library (e.g. docs-concepts-a6fe5d/tex/source/notes.tex) or its absolute path; a .tex, .md or .markdown file of one of the Project's folders.")],
) -> CallToolResult:
    """Make an existing file of a Project's folders one of its documents, exactly as ticking it in the Library's
    Manage documents and Apply does, so Thoughts builds its PDF.

    Use it for a note you wrote that the user wants as a document, or when they ask to tick one. Never edit a
    thoughts-project.json to do it. An included document stays as it is (state already), a declared but unticked
    one is ticked (included), and another file becomes a new document (added). Errors: project_not_found,
    unknown_source (not a file on this computer), not_a_candidate (a file Manage documents does not offer: another
    type, excluded by .ThoughtIgnore, or LaTeX outside tex/source without a document class), unsupported_project,
    app_update_required. Sync (start_sync) then builds it and brings it to the other devices.
    """
    return await library_document_command("add-document", dict(project=project, source=source))


@mcp.tool(annotations=ToolAnnotations(title="Accept proposals for the user", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def accept_proposals(
    proposal_ids: Annotated[list[str], Field(min_length=1, max_length=100, description="The ids of the pending proposals to accept (agent-…), as create_proposal and the other proposal tools returned them.")],
    user_request: Annotated[str, Field(min_length=3, max_length=1000, description="The user's own words in this conversation telling you to apply or accept these proposals yourself, quoted exactly.")],
    sources: Annotated[list[str] | None, Field(max_length=100, description="Optional source hints for older desktops. Current desktops locate all IDs together in Sync-managed Library sources.")] = None,
) -> CallToolResult:
    """Accept pending proposals exactly as the user's Accept in Thoughts does: the proposed text replaces the original
    in the source, and Thoughts syncs the decided files at once.

    Use it only when the user told you, in this conversation, to apply or accept the proposals yourself ("go ahead and
    apply it", "accept it yourself", "do everything yourself"). Without such words the user decides each proposal in
    Thoughts. A move pair (move_review_card) is decided whole by either of its ids. Each id answers accepted, not_found
    (decided already, or removed) or refused with the reason (source_changed: read it again; another proposal overlaps).
    Errors: invalid_request, app_update_required.
    """
    payload = dict(proposal_ids=proposal_ids, user_request=user_request)
    if sources:
        payload["sources"] = sources
    return await library_document_command("accept-proposals", payload)


IMPORT_DOWNLOAD_LIMIT = 200 * 1024 * 1024


def public_addresses(host: str, port: int, resolve=None) -> list:
    """The addresses @p host resolves to, if every one of them is a public Internet address.

    An agent chooses the URL, and what the download returns ends up in the Library: a URL that
    names this computer, the local network or a cloud metadata service (directly, or through a
    name that resolves there) is refused, so import_pdf cannot be used to read services that
    only this computer can reach.
    """
    try:
        found = sorted({info[4][0] for info in (resolve or socket.getaddrinfo)(host, port, type=socket.SOCK_STREAM)})
    except (OSError, UnicodeError) as error:
        raise ValueError(f"The host of the URL could not be resolved: {error}") from None
    for text in found:
        address = ipaddress.ip_address(text.split("%", 1)[0])
        address = getattr(address, "ipv4_mapped", None) or address
        if not address.is_global or address.is_multicast:
            raise ValueError("url must name a public Internet host, not this computer or a private network.")
    if not found:
        raise ValueError("The host of the URL has no address.")
    return found


class PublicHTTPSConnection(http.client.HTTPSConnection):
    """Connects only to an address public_addresses() accepted, so the check and the connection agree."""

    def connect(self):
        last_error = None
        for address in public_addresses(self.host, self.port):
            try:
                self.sock = socket.create_connection((address, self.port), self.timeout)
                break
            except OSError as error:
                last_error = error
        else:
            raise last_error or OSError("no address")
        self.sock = self._context.wrap_socket(self.sock, server_hostname=self.host)


class PublicHTTPSHandler(urllib.request.HTTPSHandler):
    def https_open(self, request):
        return self.do_open(PublicHTTPSConnection, request, context=self._context)


class NoPlainHTTP(urllib.request.HTTPHandler):
    def http_open(self, request):
        raise urllib.error.URLError("the download was redirected to an address that is not https")


def checked_download_url(url: str) -> str:
    parts = urllib.parse.urlsplit(url)
    if parts.scheme != "https" or not parts.hostname or parts.username or parts.password:
        raise ValueError("url must be an https URL without a user name.")
    return url


def download_pdf(url: str, directory: str) -> str:
    """Download @p url into @p directory and return the PDF's path.

    Only https, only from public hosts (every redirect is checked the same way), without proxies.
    """
    checked_download_url(url)
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}), NoPlainHTTP(),
                                         PublicHTTPSHandler(context=agent_notes.ssl_context()))
    request = urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0 (Thoughts import_pdf)"})
    try:
        with opener.open(request, timeout=120) as response:
            data = response.read(IMPORT_DOWNLOAD_LIMIT + 1)
    except urllib.error.URLError as error:
        raise ValueError(f"The PDF could not be downloaded: {getattr(error, 'reason', error)}") from None
    if len(data) > IMPORT_DOWNLOAD_LIMIT:
        raise ValueError("The PDF is larger than 200 MiB.")
    if not data.startswith(b"%PDF-"):
        raise ValueError("The URL did not return a PDF (for arXiv use the /pdf/ link).")
    path = os.path.join(directory, "download.pdf")
    Path(path).write_bytes(data)
    return path


@mcp.tool(annotations=ToolAnnotations(title="Import PDF into a Thoughts project", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=True))
async def import_pdf(
    project: Annotated[str, Field(min_length=1, max_length=2000, description="Project name (case-insensitive) or id, e.g. from create_project.")],
    name: Annotated[str, Field(min_length=1, max_length=150, description="Document name shown in the Library, e.g. the paper title.")],
    path: Annotated[str | None, Field(max_length=4096, description="Absolute path of a local PDF file.")] = None,
    url: Annotated[str | None, Field(max_length=4096, description="Or an https URL of a public web site that returns the PDF; it is downloaded and kept as the document's source link.")] = None,
) -> CallToolResult:
    """Import a PDF into a Library project, exactly as Import document in the Library does.

    Give exactly one of path or url. Thoughts copies the PDF into the project and queues its import, so the
    next Sync (start_sync) uploads it to the server. Importing a PDF the project already has changes nothing and
    reports replayed: true. The result names the document (document_id, filename) for links and review cards.
    """
    if (path is None) == (url is None):
        raise ValueError("Give exactly one of path or url.")
    payload = dict(project=project, name=name)
    with contextlib.ExitStack() as stack:
        if url is not None:
            checked_download_url(url)
            import tempfile
            directory = stack.enter_context(tempfile.TemporaryDirectory(prefix="thoughts-import-"))
            payload.update(path=await asyncio.to_thread(download_pdf, url, directory), link=url)
        else:
            # The imported PDF is uploaded with the next Sync: private locations are refused.
            try:
                payload.update(path=str(agent_notes.readable_path(os.path.abspath(os.path.expanduser(path)), "path")))
            except agent_notes.AgentNoteError as error:
                raise ValueError(error.detail) from None
        result = tool_result(await command("import-document", payload=payload))
    return linked(result, "import_pdf", {"project": (result.structuredContent or {}).get("project_id")})


@mcp.tool(annotations=ToolAnnotations(title="List review cards in Thoughts", readOnlyHint=True, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def list_review_cards(
    source: Annotated[str | None, Field(description="Source file to inspect.")] = None,
    document: Annotated[str | None, Field(description="Exact Library PDF filename to inspect.")] = None,
    start_line: LineBoundary | None = None,
    end_line: LineBoundary | None = None,
    kind: Annotated[Literal["knowledge", "project"] | None, Field(description="Only cards of this kind.")] = None,
) -> CallToolResult:
    """Inspect saved cards, due times, marks, source links and PDF placement.

    A retired card (taken out of review, history kept) also has retired: true and retired_at.
    Each card has review_kind (knowledge: material the user studies; project: about work in progress) and
    review_kind_source (card, project or default); a project card also has passage_changed (its passage
    changed since its latest answer, so it is due now), and its due_at is at most a week after its latest answer.

    Supply a source path or document filename.
    Optionally supply both one-based start and exclusive end lines to find cards overlapping a source selection.
    Each card also has its answer feedback: feedback lists the passages of the card's answer the user marked during reviews, in created_at order (an empty
    list when there are none): feedback_id, polarity ("positive" = liked, "negative" = disliked), quote (the exact
    passage), comment ("" when none), created_at, updated_at, origin (the device that made it), anchor_state ("exact":
    made on the card's current PDF; "pdf_changed": made on an earlier build, so look the quote up in the current
    answer), page (of the passage when it was made), segment_id, source_changed (whether the answer's source
    segment changed since; null when unknown), card_id (the card the feedback was made on) and shared (true when
    that is another card: feedback is shared by the cards of a document, so a card also lists the other cards'
    feedback whose passage lies inside its own answer). Use it to see what the user found clear or wrong in the answer.
    """
    if not source and not document:
        raise ValueError("Provide a source file or Library PDF filename.")
    if (start_line is None) != (end_line is None) or (start_line is not None and (not source or end_line <= start_line)):
        raise ValueError("A source range needs a source, start line, and greater exclusive end line.")
    payload = {k: v for k, v in dict(source=source, document=document, start_line=start_line, end_line=end_line, kind=kind).items() if v is not None}
    return tool_result(await command("list-review-cards", payload=payload))


TodoText = Annotated[str, Field(min_length=1, max_length=20000, description="The to-do, close to the user's words. The first line is what the To-dos list shows.")]
HiddenUntil = Annotated[str | None, Field(pattern=r"^(\d{4}-\d{2}-\d{2})?$", description="YYYY-MM-DD: stays out of the To-dos list until that day. Empty text removes it.")]
DueDate = Annotated[str | None, Field(pattern=r"^(\d{4}-\d{2}-\d{2})?$", description="Due date as YYYY-MM-DD. Empty text removes it, with its time.")]
DueTime = Annotated[str | None, Field(pattern=r"^(\d{2}:\d{2})?$", description="Due time as HH:MM (needs a due date). Empty text removes it.")]
TodoPriority = Annotated[Literal["normal", "high"] | None, Field(description="normal or high.")]
TodoWhere = Annotated[str | None, Field(max_length=2000, description="Where to do or check it, as free text. Empty text removes it.")]


def todo_fields(**fields) -> dict:
    return {key: value for key, value in fields.items() if value is not None}


@mcp.tool(annotations=ToolAnnotations(title="List to-dos in Thoughts", readOnlyHint=True, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def list_todos(
    include_hidden: Annotated[bool, Field(description="Also list to-dos hidden until a later date.")] = False,
) -> CallToolResult:
    """List the user's to-dos from the To-dos tab of Thoughts, newest first.

    Each has todo_id, revision (edit_todo needs it), text, priority, due_date, due_time, hidden_until,
    hidden, where, created_at and updated_at. hidden_count says how many are hidden until a later date;
    they are listed only with include_hidden. Diary entries and document comments are not to-dos.
    Starts Thoughts if it is closed, and reads what this Mac has: to-dos changed on another device show after a Sync.
    """
    return tool_result(await command("list-todos", payload=dict(include_hidden=include_hidden)))


@mcp.tool(annotations=ToolAnnotations(title="Add to-do in Thoughts", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def add_todo(
    text: TodoText,
    request_id: RequestId,
    hidden_until: HiddenUntil = None,
    due_date: DueDate = None,
    due_time: DueTime = None,
    priority: TodoPriority = None,
    where: TodoWhere = None,
) -> CallToolResult:
    """Add a to-do to the To-dos tab of Thoughts, when the user asks for one.

    It shows in Thoughts on this Mac at once. It reaches the user's other devices at the next Sync,
    which this tool does not start. Starts Thoughts if it is closed.
    Retry an uncertain call only with identical arguments and the same request_id.
    """
    return tool_result(await command("add-todo", payload=todo_fields(
        text=text, request_id=request_id, hidden_until=hidden_until, due_date=due_date, due_time=due_time, priority=priority, where=where)))


@mcp.tool(annotations=ToolAnnotations(title="Edit to-do in Thoughts", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def edit_todo(
    todo_id: Annotated[str, Field(pattern=r"^[A-Za-z0-9_-]{1,128}$", description="todo_id from list_todos.")],
    expected_revision: Annotated[int, Field(strict=True, ge=1, description="The to-do's revision from list_todos.")],
    text: Annotated[str | None, Field(min_length=1, max_length=20000, description="The new text of the whole to-do.")] = None,
    hidden_until: HiddenUntil = None,
    due_date: DueDate = None,
    due_time: DueTime = None,
    priority: TodoPriority = None,
    where: TodoWhere = None,
) -> CallToolResult:
    """Change a to-do, when the user asks. Only the fields given change; empty text removes a date, time or place.

    Fails with error_code todo_changed, and the current to-do in todo, if it changed since it was listed:
    show the user or read it again, and don't just repeat the edit over their change.
    It shows in Thoughts on this Mac at once. It reaches the user's other devices at the next Sync,
    which this tool does not start. Starts Thoughts if it is closed. Repeating an edit that went through is harmless.
    """
    return tool_result(await command("edit-todo", payload=todo_fields(
        todo_id=todo_id, expected_revision=expected_revision, text=text, hidden_until=hidden_until, due_date=due_date,
        due_time=due_time, priority=priority, where=where)))


Project = Annotated[str | None, Field(max_length=2000, description="Only cards of this Library project (its name, case-insensitive).")]
Document = Annotated[str | None, Field(max_length=2000, description="Only cards of this Library document: its PDF filename, name or document ID.")]


async def knowledge_command(name: str, payload: dict) -> dict:
    # Reads the review index and Library files only; Poppler may read a few PDFs for answer text.
    return await command(name, payload=payload, timeout=60)


@mcp.tool(annotations=ToolAnnotations(title="Search review cards in Thoughts", readOnlyHint=True, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def search_review_cards(
    query: Annotated[str | None, Field(max_length=2000, description="Free text, matched word by word and case-insensitively against each card's question, answer, note, tags, document and project names; best matches first.")] = None,
    tags: Annotated[list[Annotated[str, Field(min_length=1, max_length=1000)]] | None, Field(max_length=100, description="Only cards whose current tags (those of their last answer) include any of these; merged tag names are followed.")] = None,
    tag_groups: Annotated[list[Annotated[str, Field(min_length=1, max_length=1000)]] | None, Field(max_length=100, description="Only cards with a current tag in any of these tag groups, e.g. Understanding.")] = None,
    project: Project = None,
    document: Document = None,
    state: Annotated[Literal["new", "due", "overdue", "untagged_last", "reviewed", "retired", "active"] | None, Field(description="new: never answered; due: due now; overdue: due before today (new, due and overdue never include retired cards); untagged_last: last answer had no tag; reviewed: answered at least once; retired: retired by the user (kept with their history, never reviewed); active: not retired.")] = None,
    sort: Annotated[Literal["relevance", "due", "last_reviewed"] | None, Field(description="Default: relevance with a query, otherwise due.")] = None,
    limit: Annotated[int, Field(strict=True, ge=1, le=200)] = 20,
    include_answer: Annotated[bool, Field(description="Include an answer excerpt of at most 600 characters: the source text between the card's markers, else its PDF text.")] = True,
    include_history: Annotated[bool, Field(description="Include each answer still in effect, newest first: time, tags, group notes and interval.")] = True,
    include_deleted: Annotated[bool | None, Field(description="Also list answer feedback the user deleted, with deleted: true and deleted_at (for studies of the feedback; off by default).")] = None,
    kind: Annotated[Literal["knowledge", "project"] | None, Field(description="Only knowledge cards (material the user studies) or only project cards (about work the user is writing or building).")] = None,
) -> CallToolResult:
    """Find the user's review cards (read-only), with what they answered and when.

    Each card has card_id, question, note, document (name, filename, document_id), project, source
    (path and lines of its answer when linked), current_tags, status (due, overdue, scheduled, never or retired),
    due_at (null for never and retired), retired_at (only for retired cards), overdue_days, interval_days, review_count,
    lapse_count, wrong_count, last_reviewed_at, answer, history and feedback. A retired card was taken out of review by
    the user but keeps its history and schedule; it is never due. Deleted cards are never returned.
    review_kind is knowledge or project, review_kind_source card (chosen for the card), project (its Project's) or default.
    A project card describes work in progress, not what the user knows: it comes back at most a week after its latest
    answer (its due_at says when), and passage_changed says its passage changed since that answer (it is due now).
    tag_groups lists the user's tag groups.
    feedback lists the passages of the card's answer the user marked during reviews, in created_at order (an empty
    list when there are none): feedback_id, polarity ("positive" = liked, "negative" = disliked), quote (the exact
    passage), comment ("" when none), created_at, updated_at, origin (the device that made it), anchor_state ("exact":
    made on the card's current PDF; "pdf_changed": made on an earlier build, so look the quote up in the current
    answer), page (of the passage when it was made), segment_id, source_changed (whether the answer's source
    segment changed since; null when unknown), card_id (the card the feedback was made on) and shared (true when
    that is another card: feedback is shared by the cards of a document, so a card also lists the other cards'
    feedback whose passage lies inside its own answer). Use it to see what the user found clear or wrong in the answer.
    Works whether or not Thoughts is running; it reflects the cards as of the index's indexed_at.
    """
    payload = {k: v for k, v in dict(query=query, tags=tags, tag_groups=tag_groups, project=project, document=document, state=state,
                                     sort=sort, limit=limit, include_answer=include_answer, include_history=include_history,
                                     include_deleted=include_deleted, kind=kind).items() if v is not None}
    return tool_result(await knowledge_command("search-review-cards", payload))


@mcp.tool(annotations=ToolAnnotations(title="Profile the user's knowledge of a topic", readOnlyHint=True, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def knowledge_profile(
    topic: Annotated[str, Field(min_length=1, max_length=2000, description="The concept or question, in a few words, e.g. \"GRPO advantage\".")],
    project: Project = None,
    document: Document = None,
    limit: Annotated[int, Field(strict=True, ge=1, le=200, description="At most this many matching cards are classified.")] = 40,
    learner: Annotated[bool | None, Field(description="Include what all of the user's cards say about them in general (learner). Default: only when fewer than 3 cards match.")] = None,
) -> CallToolResult:
    """What the user knows about a topic, from their review cards (read-only).

    Classifies each matching card as solid, shaky, unknown (not understood) or unreviewed, from the
    tags of its answers (the latest weighs most), lapses, interval length and how overdue it is.
    Retired cards (taken out of review, history kept) count with their history, are never overdue, and
    their reason ends with "retired"; deleted cards are left out.
    Returns counts, the cards per class (question, document and a one-line reason such as
    "last 3 answers: Correct, Memorized, Correct; interval 25 d"), a short plain-language summary,
    and the tag-to-level mapping used (the user's knowledge-tag-levels.json, or the default mapping).
    A card's signals give the tags of its last answer from the user's other tag groups, such as Interest
    ("Very interesting") and Effort ("Studied"); the summary ends with how typical each one is.
    When fewer than 3 cards match (or with learner), learner describes all of the user's cards: counts per
    class, the documents studied most with their mix and typical interest, the groups' typical tags,
    questions they know well and struggle with, and their latest liked and disliked answer passages.
    Only knowledge cards are classified. Project cards (about work the user is writing or building) say nothing about
    what the user knows: when some match, they are listed apart under project_cards (count, and the first 20 with
    card_id, question, document and project) with one summary line, and the learner overview leaves them out.
    Call it once per topic before explaining or editing, then calibrate; never change cards because of it.
    """
    payload = {k: v for k, v in dict(topic=topic, project=project, document=document, limit=limit, learner=learner).items() if v is not None}
    return tool_result(await knowledge_command("knowledge-profile", payload))


# ---------------------------------------------------------------- agent notes to the phone
# Protocol: thoughts-server protocol/agent-notes.md. The adapter talks to the Thoughts server
# directly with this Mac's device token; the app does not need to run.

async def run_blocking(function, *args, **kwargs):
    """Run blocking HTTP/Chrome work in a daemon thread (a long-poll must not delay shutdown)."""
    loop = asyncio.get_running_loop()
    future = loop.create_future()

    def settle(result, error):
        if not future.done():
            future.set_exception(error) if error is not None else future.set_result(result)

    def target():
        try:
            result, error = function(*args, **kwargs), None
        except BaseException as caught:  # delivered to the awaiting tool call
            result, error = None, caught
        with contextlib.suppress(RuntimeError):  # loop already closed
            loop.call_soon_threadsafe(settle, result, error)

    threading.Thread(target=target, daemon=True, name="agent-notes-call").start()
    return await future


async def agent_note_call(function, *args, **kwargs) -> dict:
    try:
        return await run_blocking(function, *args, **kwargs)
    except agent_notes.AgentNoteError as error:
        return error.as_dict()
    finally:
        with contextlib.suppress(Exception):
            ensure_reply_watcher()


UUID_PATTERN = r"^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$"
NoteId = Annotated[str, Field(pattern=UUID_PATTERN, description="The note's UUID, as returned by send_note or list_notes.")]
CardId = Annotated[str | None, Field(max_length=128, description="Review card UUID (card_id from search_review_cards or list_review_cards, or the ID in the user's \"Copy for agent\" text).")]
DocumentId = Annotated[str | None, Field(max_length=128, description="Library document ID.")]
MAX_INLINE_IMAGE = 4 * 1024 * 1024


def absolute_path(value: str | None, name: str) -> None:
    if value is not None and not Path(value).expanduser().is_absolute():
        raise ValueError(f"{name} must be an absolute path.")


def preview_image(result: dict) -> list:
    """send_note(preview=True): the picture as image content, so the agent sees it at once."""
    path = Path(result.get("image_path") or "")
    if not result.get("preview") or not path.is_file() or path.stat().st_size > MAX_INLINE_IMAGE:
        return []
    media_type = (result.get("image") or {}).get("media_type") or "image/png"
    return [ImageContent(type="image", data=base64.b64encode(path.read_bytes()).decode("ascii"), mimeType=media_type)]


@mcp.tool(annotations=ToolAnnotations(title="Send a note to the phone", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=True))
async def send_note(
    title: Annotated[str, Field(min_length=1, max_length=200, description="Short title, shown on the phone and in its notification.")],
    image_path: Annotated[str | None, Field(max_length=4096, description="Absolute path of a PNG or JPEG to send as is (at most 8192 px per side, 40 megapixels, 20 MiB).")] = None,
    html: Annotated[str | None, Field(max_length=2000000, description="A complete HTML page to render (480 CSS px wide, 2.5x). Self-contained: inline styles, inline <svg>, pictures as data: URIs. Scripts do not run and nothing is loaded from the network or from files; use markdown for math.")] = None,
    html_path: Annotated[str | None, Field(max_length=4096, description="Absolute path of an HTML file to render like html; pictures and style sheets it names inside its own folder are put into the page.")] = None,
    markdown: Annotated[str | None, Field(max_length=1000000, description="Markdown to render; math in $...$, $$...$$, \\(...\\) or \\[...\\] is typeset with KaTeX.")] = None,
    message: Annotated[str | None, Field(max_length=4000, description="Optional text shown above the image on the phone.")] = None,
    review_card_id: CardId = None,
    document_id: DocumentId = None,
    document_filename: Annotated[str | None, Field(max_length=512, description="Library PDF filename, informational.")] = None,
    conversation_id: Annotated[str | None, Field(max_length=128, description="Current agent conversation ID, recorded as the note's origin.")] = None,
    note_id: Annotated[str | None, Field(pattern=UUID_PATTERN, description="UUID for this note; omit to generate one. Retrying with the same note_id and content does not send twice.")] = None,
    preview: Annotated[bool, Field(description="Render and check the note and return its picture without sending anything. Look at it before you send.")] = False,
    replaces_note_id: Annotated[str | None, Field(pattern=UUID_PATTERN, description="A note of yours this one corrects: it is deleted once this one is sent, so the phone shows only the corrected note. A note the user replied to is kept.")] = None,
) -> CallToolResult:
    """Send a picture to the user's phone in Thoughts, where they can draw on it (pen, highlighter, colours) and send it back.

    Give exactly one of image_path, html, html_path or markdown. HTML and Markdown are rendered
    on this Mac with headless Google Chrome as a phone-width page (480 CSS px at 2.5x, i.e.
    1200 px wide), as tall as the content up to 8192 px (taller pages are clipped; see warnings).
    The page is rendered in isolation: its scripts do not run, and it can load nothing from the
    network or from files, only inline styles and data: pictures (warnings name what was left
    out). Typeset math with markdown, where $...$ goes through KaTeX. image_path and html_path
    must not lead into hidden folders of the home directory, ~/Library or system folders.
    Check before you send, because the phone shows the note at once: call send_note with preview=true,
    which returns the picture without sending it, look at it (overlapping or cut-off labels, numbers,
    notation, links), fix it if necessary, then call publish_note with its preview_id. For multiple parts,
    publish each checked part immediately before drafting the next. Never send a second copy to fix a note: send the
    corrected note with replaces_note_id (the earlier note is deleted and the phone keeps only the new
    one). A note with the same title as one this conversation sent in the last 10 minutes that has no
    reply yet replaces it by itself; give a separate note a title of its own.
    How to write a note:
    - Diagram first. When answering a photo of the user's page, redraw their diagram in their
      layout (same grid, labels, boxes and arrows), with their marks in black. Draw corrections
      on top of it: strike through or circle what is wrong, and write the fix next to it. Don't
      replace their figure with a generic table or with prose.
    - Explain a mechanism as a small schematic (boxes and arrows in inline <svg>) rather than a
      paragraph.
    - Text: at most 3 short lines under the picture, one idea per line. Over ~40 words means it
      is too long; split it into two notes.
    - Colour like a teacher's pen: text is black; red (#c62828) only on what is wrong, green
      (#2e7d32) only on what is right, grey for neutral background (e.g. masked cells). Never
      colour whole sentences.
    - One topic per note, with a title that says what it covers.
    - Inside <svg>, use <tspan font-weight="700"> for bold; HTML tags like <b> don't render there.
    - Sources: wrap a reference in a link and the user can tap it on the phone. A page of a Library
      PDF: <a href="<Library filename>.pdf#page=53">p. 53</a> (the page as printed, 1-based; #page=N
      alone means document_filename's PDF); a paper or web page: <a href="https://arxiv.org/abs/…">.
      Links inside <svg> work too. Other links are dropped with a warning.
    When the note answers a reply or a page, follow the user's answering rules (the fixed part of their
    Mental Model: get_note_reply and get_note hand them over with the reply or page; note_rules shows them).
    Attach the note to a review card
    (review_card_id; the server then fills document_id and the card's question) or a document,
    so the user finds it again from that card or document. The note records this conversation
    (its link opens from the phone's Agent notes); it does not list the conversation under the
    card's or document's Project.
    With preview=true it returns preview, preview_id, note_id, image_path, the picture, links, warnings and next_step,
    and sends nothing. Otherwise it returns replaced_note_id (when it replaced a note), note_id, delivery.live (a phone is listening right now), listeners, deliveries (the
    phones that already stored this note; empty for a new note), reply_listening.state
    ("listening" when this conversation runs thoughts-watch-replies or waits in get_note_reply;
    otherwise the phone shows the user that no agent is listening for their reply), the local folder
    and image path (~/Thoughts/agent-notes/<time>-<title>-<id8>/note.png), the image size, links
    (each tappable link's target and text), warnings and next_step: what to do or tell the user now. Errors: renderer_unavailable or
    render_failed (send a PNG via image_path instead), path_refused (the file is in a private
    location), unsupported_image, agent_note_too_large, no_credentials, server_unreachable.
    """
    absolute_path(image_path, "image_path")
    absolute_path(html_path, "html_path")
    # The note carries its conversation (opened from the phone's Agent notes); a study conversation
    # is not listed under the Projects or review cards its notes are about.
    valid_id = conversation_id if conversation_id and UUID.fullmatch(conversation_id) else None
    try:
        conversation = await asyncio.to_thread(current_conversation, valid_id)
    except Exception as error:  # the link is optional: never fail the note over it
        print(f"thoughts MCP: note sent without its conversation: {error}", file=sys.stderr)
        conversation = None
    result = await agent_note_call(
        agent_notes.send_note, title, image_path=image_path, html=html, html_path=html_path, markdown=markdown, message=message,
        review_card_id=review_card_id, document_id=document_id, document_filename=document_filename,
        conversation_id=conversation_id, note_id=note_id, conversation=conversation, preview=preview,
        replaces_note_id=replaces_note_id)
    return tool_result(result, extra=preview_image(result))


@mcp.tool(annotations=ToolAnnotations(title="Publish a checked note to the phone", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=True))
async def publish_note(preview_id: Annotated[str, Field(pattern=UUID_PATTERN, description="The preview_id returned by send_note(preview=true) in this session.")]) -> CallToolResult:
    """Send the exact picture, links, attachments and message you just inspected. Pass only preview_id.

    Publish each checked part before composing the next. For corrections, preview again with the same
    note_id and use the new preview_id. On an uncertain send retry with the same preview_id.
    The local cache holds up to 12 recent previews for 30 minutes and expires on restart.
    """
    return tool_result(await agent_note_call(agent_notes.previews.publish, preview_id))


@mcp.tool(annotations=ToolAnnotations(title="List notes sent to the phone", readOnlyHint=True, destructiveHint=False, idempotentHint=True, openWorldHint=True))
async def list_notes(
    review_card_id: CardId = None,
    document_id: DocumentId = None,
    limit: Annotated[int, Field(strict=True, ge=1, le=200)] = 20,
) -> CallToolResult:
    """List agent notes (read-only), newest first, optionally only those of one review card or document.

    Each note has note_id, title, message, created_at, image size, document_id, review_card_id,
    review_question, delivered_at/delivered_device_id/opened_at (the first phone that received
    and showed it), deliveries (every phone that received it: device_id, delivered_at, opened_at;
    missing on older servers), its replies (oldest first) and local_folder when it is in this
    Mac's notes folder.
    """
    return tool_result(await agent_note_call(agent_notes.list_notes, review_card_id=review_card_id, document_id=document_id, limit=limit))


@mcp.tool(annotations=ToolAnnotations(title="List replies to notes", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=True))
async def list_note_replies(
    note_id: Annotated[str | None, Field(pattern=UUID_PATTERN, description="Only replies to this note (all of them).")] = None,
    after: Annotated[int | None, Field(strict=True, ge=0, description="Only replies with a larger sequence number.")] = None,
) -> CallToolResult:
    """Fetch the phone's replies to notes this Mac sent, download them into the notes folder and list them.

    Without arguments: downloads what is new and lists the newest replies in the folder.
    Each reply has reply_id, note_id, note_title, sequence, created_at, stroke_count, message,
    sources and sources_rule (what the user lets your answer use: none, linked_pdf, library or
    library_and_mental_model; follow sources_rule), image_path (the annotated picture),
    strokes_path (the stroke JSON) and new (downloaded now).
    Use get_note_reply to look at one reply's image.
    """
    return tool_result(await agent_note_call(agent_notes.list_replies, note_id=note_id, after=after))


def this_conversation_id() -> str | None:
    """The calling conversation's ID (Claude Code session or Codex thread), or None when unknown."""
    try:
        conversation = current_conversation(None)
    except Exception:  # noqa: BLE001 - claims then go out as this Mac's device-wide agent
        return None
    return conversation.get("conversation_id") if conversation else None


def handling_for(item_id: str, *, need_rules: bool = True) -> dict:
    """Claim a reply or page for this conversation (only when it covers it) and add the answering rules."""
    handling = agent_notes.claim_item(item_id, this_conversation_id())
    added = {"handling": handling}
    if need_rules and handling["state"] in ("yours", "unknown"):
        rules = agent_notes.answering_rules()
        added["answering_rules"] = rules.get("text") or f"(not available: {rules.get('missing')})"
        added["delivery"] = ("For multiple parts, preview only the first useful part, check the picture, "
                             "call publish_note(preview_id) now, then repeat for each remaining part.")
    if handling.get("next_step"):
        added["next_step"] = handling["next_step"]
    return added


def reply_result(note_id: str, entry: dict | None, waited: float) -> CallToolResult:
    if entry is None:
        result = {"note_id": note_id, "status": "no_reply_yet", "error_code": "no_reply_yet", "waited_seconds": waited,
                  "detail": "No reply to this note yet.",
                  "next_step": "Ask the user to annotate the note on the phone and tap Send, then call get_note_reply again with wait_seconds."}
        return tool_result(result, is_error=False)
    result = {**entry, "status": "replied", "strokes": agent_notes.stroke_summary(entry.get("strokes_path"), entry.get("stroke_count"))}
    extra = []
    # None for a reply of words alone to a page without a picture.
    path = Path(entry["image_path"]) if entry.get("image_path") else None
    size = path.stat().st_size if path and path.is_file() else 0
    if 0 < size <= MAX_INLINE_IMAGE:
        extra.append(ImageContent(type="image", data=base64.b64encode(path.read_bytes()).decode("ascii"),
                                  mimeType=entry.get("media_type") or "image/png"))
        result["image_included"] = True
    else:
        result["image_included"] = False
        if path is not None:
            result["image_note"] = f"The annotated image is {size} bytes, over 4 MB; open image_path to look at it."
    # The picture the user sent with the reply (the glasses camera): what their words are about.
    photo = Path(entry["photo_path"]) if entry.get("photo_path") else None
    if photo is not None:
        photo_size = photo.stat().st_size if photo.is_file() else 0
        result["photo_included"] = 0 < photo_size <= MAX_INLINE_IMAGE
        if result["photo_included"]:
            extra.append(ImageContent(type="image", data=base64.b64encode(photo.read_bytes()).decode("ascii"),
                                      mimeType=entry.get("photo_media_type") or "image/jpeg"))
        else:
            result["photo_note"] = f"The photo is {photo_size} bytes, over 4 MB; open photo_path to look at it."
    return tool_result(result, is_error=False, extra=extra)


@mcp.tool(annotations=ToolAnnotations(title="Locate passages in current Thoughts source", readOnlyHint=True, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def get_edit_context(
    document: Annotated[str, Field(min_length=1, max_length=512, description="Library PDF filename or document ID")],
    section: Annotated[str | None, Field(min_length=1, max_length=250, description="Section heading or inferred number, e.g. 2.2")] = None,
    passage: Annotated[str | None, Field(min_length=1, max_length=3000, description="Exact selected words")] = None,
    scope: Literal["passage", "my_recent_edits"] = "passage",
) -> CallToolResult:
    """Find current editable text, protected lines and source SHA-256 without Sync. Recent edits are
    changes since the last local acceptance, not verified authorship. Missing or ambiguous evidence
    needs clarification. Never infer ownership from the PDF alone."""
    result = await run_blocking(edit_context.context, agent_notes.library_pdf_dir().parent, document,
                                section=section, targets=[("selection", passage)] if passage else (),
                                recent=scope == "my_recent_edits")
    return tool_result(result, is_error=False)


@mcp.tool(annotations=ToolAnnotations(title="Get a page the phone sent", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=True))
async def get_note(
    note_id: NoteId,
    include_note_image: Annotated[bool | None, Field(description="Auto by default. True fetches the picture, false requests text only.")] = None,
) -> CallToolResult:
    """Read and claim a page. Send to Agent includes the current edit_context for anchored text;
    follow next_step. Call again with include_note_image=true for visual checks. Other pages keep
    their image and answering rules. Respect handling.state and do not answer another session's page."""
    try:
        entry = await run_blocking(agent_notes.get_page, note_id, include_note_image=include_note_image)
        entry.update(await run_blocking(handling_for, note_id, need_rules=not entry.get("copy_for_agent")))
    except agent_notes.AgentNoteError as error:
        return tool_result(error.as_dict())
    if entry.get("copy_for_agent"):
        # Only expand a handoff that this conversation may act on.
        if (entry.get("handling") or {}).get("state") in ("taken", "not_yours"):
            return tool_result(entry, is_error=False)
        context = await run_blocking(edit_context.for_note, agent_notes.library_pdf_dir().parent, entry)
        if context:
            entry["edit_context"] = context
            if "no_identifiable_recent_edits" in context.get("warnings", []):
                entry["next_step"] = ("No recent edits could be isolated. Ask the user to select their passage. "
                                      "Leave the rest of the document unchanged.")
                return tool_result(entry, is_error=False)
        if entry.get("image_deferred"):
            entry["image_hint"] = "Call get_note again with include_note_image=true if layout, drawing or a mismatch matters."
        # What its last line asks is done as for the same text pasted: proposals and notes
        # change nothing until the user accepts or reads them; anything else waits for the user's yes. The
        # connector's get_note says the same (COPY_FOR_AGENT_NEXT_STEP).
        entry["next_step"] = ("This is the user's Copy for agent text from Thoughts (message: the document, where they are, "
                              "the selection, their feedback), sent to this conversation as if pasted. Do what its last line "
                              "asks now, as you would for the same text pasted here: proposals for the feedback (create_proposals) "
                              "and agent notes for the questions (send_note, attached to this document, following note_rules). "
                              "Proposals and notes change nothing until the user accepts or reads them. For anything else it asks "
                              "(running jobs or commands that change things, deleting, sending messages, editing files directly), "
                              "say what you would do and wait for the user's yes here. If it asks nothing, say in one line what "
                              "you received and wait for the user's request.")
    extra = []
    path = Path(entry["image_path"]) if entry.get("image_path") else None
    size = path.stat().st_size if path and path.is_file() else 0
    if 0 < size <= MAX_INLINE_IMAGE:
        extra.append(ImageContent(type="image", data=base64.b64encode(path.read_bytes()).decode("ascii"), mimeType=entry["media_type"]))
        entry["image_included"] = True
    else:
        entry["image_included"] = False
    return tool_result(entry, is_error=False, extra=extra)


@mcp.tool(annotations=ToolAnnotations(title="Get the phone's reply to a note", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=True))
async def get_note_reply(
    note_id: NoteId,
    wait_seconds: Annotated[int, Field(strict=True, ge=0, le=600, description="Wait up to this long for a reply when none has arrived yet; 0 checks once.")] = 0,
) -> CallToolResult:
    """The newest reply to a note: the picture as the user annotated it on the phone, with their strokes.

    Returns at once when a reply exists, otherwise waits up to wait_seconds for one; while it
    waits, the phone shows the user that the agent is listening for this note. Writes it to
    the notes folder and returns reply metadata, image_path, strokes_path, a stroke summary
    (count, tools, colours) and the annotated image itself (when <= 4 MB) so you can look at it.
    When the user sent a picture with the reply (photo_path, photo_capture: taken with their
    glasses), it comes as a second image: act on their words with that picture.
    sources says what the user lets your answer use (none: no Thoughts documents; linked_pdf:
    only the note's PDF; library: any Library document but not the Mental Model;
    library_and_mental_model: everything) and sources_rule says it in words: it narrows the
    grounding the answering rules ask for, so follow it.
    When nothing arrived in time the result is not an error: status and error_code are
    no_reply_yet; call again later. Keep wait_seconds below the client's tool timeout.
    A reply it returns is claimed for this conversation when this conversation covers it (its
    note, or a topic it owns): handling.state "yours" means answer it, following
    answering_rules; "taken" means another agent (the reply agent, another session) answers it;
    "not_yours" means read it but leave the answer to the agent that covers it.
    """
    loop = asyncio.get_running_loop()
    started = loop.time()
    try:
        entry = await run_blocking(agent_notes.wait_for_reply, note_id, wait_seconds)
        if entry is not None and entry.get("reply_id"):
            entry = {**entry, **await run_blocking(handling_for, entry["reply_id"])}
    except agent_notes.AgentNoteError as error:
        return tool_result(error.as_dict())
    finally:
        with contextlib.suppress(Exception):
            ensure_reply_watcher()
    return reply_result(note_id, entry, round(loop.time() - started, 1))


@mcp.tool(annotations=ToolAnnotations(title="The user's answering rules", readOnlyHint=True, destructiveHint=False, idempotentHint=True, openWorldHint=True))
async def note_rules() -> CallToolResult:
    """The user's rules for answering their replies, pages and glasses captures, the same for every agent on every
    computer: the fixed part of their Mental Model (the Library note mental-model.md, above the part Refresh writes)
    as the user accepted it, served by the Thoughts server; it also holds their own words. Follow them whenever you
    answer a reply or a page. The user changes them by editing that part or by accepting proposals to it."""
    try:
        rules = await run_blocking(agent_notes.answering_rules)
    except agent_notes.AgentNoteError as error:
        return tool_result(error.as_dict())
    return tool_result(rules, is_error=False)


@mcp.tool(annotations=ToolAnnotations(title="The user's Mental Model", readOnlyHint=True, destructiveHint=False, idempotentHint=True, openWorldHint=True))
async def mental_model() -> CallToolResult:
    """The user's Mental Model, the Library note mental-model.md served by the Thoughts server: the one copy every
    agent on every computer reads. First its fixed part, which the user writes: their answering rules (note_rules
    shows only these) and their own words. Then the learned part, which Review > Mental Model > Refresh writes from
    their review cards, starred feedback and drawings: what they know well, their gaps, what loses them in an
    explanation, their words and notation, how they draw, and how to explain a new topic to them. Read it before
    explaining something, answering a technical question or writing a note for the user, then follow it. Card
    citations link the card (thoughts-card:<card id>). Proposals go only into the fixed part: the learned part is
    rewritten by Refresh."""
    try:
        page = await run_blocking(agent_notes.mental_model)
    except agent_notes.AgentNoteError as error:
        return tool_result(error.as_dict())
    return tool_result(page, is_error=False)


TopicList = Annotated[list[str] | None, Field(max_length=200)]


@mcp.tool(annotations=ToolAnnotations(title="Become responsible for a topic's notes", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=True))
async def own_topic(
    label: Annotated[str, Field(min_length=1, max_length=200, description="What the topic is, as the user named it, e.g. Reading group.")],
    document_ids: Annotated[TopicList, Field(description="Library document IDs whose notes, replies and pages are this topic.")] = None,
    review_card_ids: Annotated[TopicList, Field(description="Review card IDs whose notes are this topic.")] = None,
    title_tags: Annotated[TopicList, Field(description="A note is in the topic when its title contains one of these (any case), e.g. [Reading group].")] = None,
    captures: Annotated[bool, Field(description="This conversation also answers the glasses captures (the reply agent then leaves them to the owners).")] = False,
) -> CallToolResult:
    """Only when the user makes this conversation responsible for the agent notes of a topic: replies to notes in the
    topic (whoever sent them) and pages the user sends on it then come to this conversation, and the Thoughts reply
    agent steps aside while it listens (it answers after 10 minutes what is left unanswered). The ownership lasts while
    thoughts-watch-replies runs in this conversation (it prints the topic's replies and PAGE lines); release_topic ends
    it. Answer them following the user's answering rules."""
    conversation_id = this_conversation_id()
    if not conversation_id:
        return tool_result({"error_code": "no_conversation", "detail": "This conversation could not be identified, so it cannot own a topic."})
    try:
        owner = await run_blocking(agent_notes.own_topic, conversation_id, label, document_ids, review_card_ids, title_tags, captures)
    except agent_notes.AgentNoteError as error:
        return tool_result(error.as_dict())
    owner["next_step"] = ("Keep thoughts-watch-replies running in this conversation (start it as a background monitor if it "
                          "does not run): the ownership lasts while it listens.")
    return tool_result(owner, is_error=False)


@mcp.tool(annotations=ToolAnnotations(title="Stop being responsible for a topic", readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=True))
async def release_topic(
    owner_id: Annotated[str | None, Field(pattern=r"^[0-9a-f]{24}$", description="The topic's owner_id from own_topic; leave it out to release every topic this conversation owns.")] = None,
) -> CallToolResult:
    """When the user takes a topic back from this conversation (or hands it to another agent): ends the ownership,
    so the Thoughts reply agent answers the topic's replies and pages again."""
    try:
        released = await run_blocking(agent_notes.release_topic, owner_id, this_conversation_id())
    except agent_notes.AgentNoteError as error:
        return tool_result(error.as_dict())
    return tool_result(released, is_error=False)


@mcp.tool(annotations=ToolAnnotations(title="A drawing the user made on a page", readOnlyHint=True, destructiveHint=False, idempotentHint=True, openWorldHint=True))
async def get_drawing(
    drawing: Annotated[str, Field(max_length=2000, description="The drawing's link (…/app/#/drawing/<id>) or id, as the user gave it; empty for their newest drawing.")] = "",
    count: Annotated[int, Field(ge=1, le=drawings.MAX_DRAWINGS, description="Without a drawing given: how many of the newest drawings, newest first.")] = 1,
) -> CallToolResult:
    """What the user drew in Thoughts: pencil strokes on a page of a PDF or of an HTML page (a live website too),
    as a picture of the page as they saw it with their strokes on top, with the document, the page and the address
    it showed. Call it whenever the user refers to a drawing ("my drawing", "what I drew", "check my latest
    drawing", "the part I circled") or pastes a drawing link (…/app/#/drawing/<id>), before you answer: the
    strokes are what they mean. Without a drawing given it returns their newest drawing in the whole Library
    (count: the newest few). A drawing made moments ago reaches the server at the drawing device's next Sync."""
    try:
        text, structured, pictures, failed = await run_blocking(drawings.get_drawing, agent_notes.default_client(), drawing, count)
    except agent_notes.AgentNoteError as error:
        return tool_result(error.as_dict())
    images = [ImageContent(type="image", data=base64.b64encode(png).decode("ascii"), mimeType="image/png") for png in pictures]
    return CallToolResult(content=[TextContent(type="text", text=text), *images], structuredContent=structured, isError=failed)


if __name__ == "__main__":
    mcp.run(transport="stdio")
