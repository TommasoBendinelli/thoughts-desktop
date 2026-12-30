#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Following the server's move to one kind of folder, against a real server process.

A Mac's Library is synced from the server's synthetic Library (its own migration test), edited
offline in every way "What a client does" names (docs/one-folder-kind.md of the server), and
synced again after the server's migration. The native publisher and the app's own migration and
catalogue code run; everything lives in a temporary directory.

  <thoughts-server>/.venv/bin/python folder_moves_server.py --bin <build>/bin --server <thoughts-server> [--only NAME] [--keep]
"""
from __future__ import annotations

import argparse
import hashlib
import http.server
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import traceback
import urllib.error
import urllib.request
import uuid
from pathlib import Path

sys.dont_write_bytecode = True
parser = argparse.ArgumentParser()
parser.add_argument("--bin", type=Path, required=True)
parser.add_argument("--server", type=Path, required=True)
parser.add_argument("--only")
parser.add_argument("--keep", action="store_true")
ARGS = parser.parse_args()
ARGS.bin, ARGS.server = ARGS.bin.resolve(), ARGS.server.resolve()
sys.path[:0] = [str(Path(__file__).resolve().parent), str(ARGS.server / "src"), str(ARGS.server / "tests")]

from publish_golden import free_port  # noqa: E402
from test_one_folder_kind_migration import APP_TOKEN, APPS, DONE, EMPTY, FIRST, OTHER, Library  # noqa: E402

from thoughts_server import project_configuration as pc  # noqa: E402
from thoughts_server.models import BuildInputSnapshot, Device  # noqa: E402

PHONE = "phone-token-of-the-synthetic-library"
EMPTY_SHA = hashlib.sha256(b"").hexdigest()


def sha(content):
    return hashlib.sha256(content).hexdigest()


class Server:
    def __init__(self, library, workspace):
        self.library, self.workspace, self.process = library, workspace, None
        self.port = free_port()
        self.url = f"http://127.0.0.1:{self.port}"
        self.sequence = 0
        with library.session() as session:
            for snapshot in session.query(BuildInputSnapshot):  # made up, and not one the API can answer with
                session.delete(snapshot)
            session.add(Device(id="phone", name="Phone", token_hash=sha(PHONE.encode()), enabled=True,
                               capabilities=["project_manifest_v6", "project_manifest_v6_migration"]))
            session.commit()

    def start(self):
        home = self.workspace / "home"
        home.mkdir(exist_ok=True)
        self.log = open(self.workspace / "server.log", "ab")
        self.process = subprocess.Popen(
            [sys.executable, "-c", "from thoughts_server.cli import server_main; server_main()"], cwd=home,
            stdout=self.log, stderr=subprocess.STDOUT, env={
                "PATH": os.environ["PATH"], "HOME": str(home), "PYTHONPATH": str(ARGS.server / "src"), "PYTHONDONTWRITEBYTECODE": "1",
                "THOUGHTS_DATABASE_URL": self.library.url, "THOUGHTS_STATE_ROOT": str(self.workspace / "server-state"),
                "THOUGHTS_OBJECT_ROOT": str(self.library.store.root), "THOUGHTS_DOCS_ROOT": str(self.library.root),
                "THOUGHTS_WORKTREE_ROOT": str(self.library.root), "THOUGHTS_API_HOST": "127.0.0.1", "THOUGHTS_API_PORT": str(self.port),
                "THOUGHTS_BOOTSTRAP_TOKENS": "{}", "THOUGHTS_PROVIDER_SYNC_ENABLED": "false"})
        for _ in range(300):
            try:
                self.request("GET", "/v1/sources")
                return
            except (urllib.error.URLError, ConnectionError):
                assert self.process.poll() is None, (self.workspace / "server.log").read_text()[-3000:]
                time.sleep(0.2)
        raise RuntimeError("the server did not start")

    def stop(self):
        if self.process and self.process.poll() is None:
            self.process.terminate()
            self.process.wait(timeout=20)
            self.log.close()

    def request(self, method, path, payload=None, content=None, headers=None, token=PHONE):
        headers = {"Authorization": "Bearer " + token, "X-Thoughts-Client-Capabilities": "project_manifest_v6,project_manifest_v6_migration", **(headers or {})}
        if payload is not None:
            content, headers["Content-Type"] = json.dumps(payload).encode(), "application/json"
        request = urllib.request.Request(self.url + path, data=content, method=method, headers=headers)
        with urllib.request.build_opener(urllib.request.ProxyHandler({})).open(request, timeout=60) as response:
            return json.loads(response.read() or b"null")

    def upload(self, content, media="text/plain; charset=utf-8", token=PHONE):
        self.request("POST", "/v1/objects", content=content, headers={"Content-Type": media, "X-Content-SHA256": sha(content)}, token=token)
        return sha(content)

    def heads(self):
        return {item["path"]: item for item in self.request("GET", "/v1/sources")["sources"] if not item.get("deleted")}

    def edit(self, path, content):
        """An edit of another device."""
        head = self.heads().get(path)
        self.sequence += 1
        self.upload(b"")
        base = head["sha256"] if head else EMPTY_SHA
        return self.request("POST", "/v1/sources/apply", payload={
            "operation_id": str(uuid.uuid4()), "device_sequence": self.sequence, "path": path, "base_revision": head["revision"] if head else 0,
            "base_sha256": base, "base_object_sha256": head["object_sha256"] if head else base, "content_sha256": self.upload(content),
            "client_timestamp": "2026-12-30T10:00:00Z"})

    def migrate(self):
        self.stop()
        report = self.library.apply()
        self.start()
        return report


class LosesAnswer(http.server.BaseHTTPRequestHandler):
    """Hands every request to the server, but cuts the connection instead of answering a publication."""
    target = ""
    protocol_version = "HTTP/1.0"

    def forward(self):
        length = int(self.headers.get("Content-Length") or 0)
        headers = {key: value for key, value in self.headers.items() if key.lower() not in ("host", "content-length", "connection", "accept-encoding")}
        request = urllib.request.Request(self.target + self.path, data=self.rfile.read(length) if length else None, method=self.command, headers=headers)
        try:
            with urllib.request.build_opener(urllib.request.ProxyHandler({})).open(request, timeout=60) as response:
                status, body = response.status, response.read()
        except urllib.error.HTTPError as error:
            status, body = error.code, error.read()
        if self.command == "POST" and self.path.startswith(("/v1/source-publications", "/v1/sources/apply")):
            self.close_connection = True
            self.connection.close()
            return
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    do_GET = do_POST = do_PUT = do_HEAD = forward

    def log_message(self, *arguments):
        pass


class Mac:
    def __init__(self, server, workspace):
        self.server, self.root = server, workspace / "mac"
        self.docs, self.state, self.data = (self.root / name for name in ("docs", "app/thoughts-server", "data"))
        for directory in (self.docs, self.state, self.data, self.root / "home"):
            directory.mkdir(parents=True)

    def run(self, *command, check=True):
        environment = {"PATH": os.environ["PATH"], "HOME": str(self.root / "home"), "THOUGHTS_TOKEN": APP_TOKEN,
                       "THOUGHTS_PUBLISHER_TOKEN": APP_TOKEN, "NO_PROXY": "127.0.0.1", "QT_QPA_PLATFORM": "offscreen"}
        result = subprocess.run([str(part) for part in command], capture_output=True, text=True, env=environment, timeout=120)
        if check:
            assert result.returncode == 0, "\n".join([
                Path(command[0]).name, *(line for line in (result.stdout + result.stderr).splitlines() if "THOUGHTS_SYNC_EVENT" not in line)][-7:])
        return result

    def publisher(self, *arguments, url=None, check=True):
        paths = ["--root", self.docs, "--manifest", self.data / "source-manifest.json", "--state", self.state / "source-publication.json",
                 "--bootstrap-state", self.data / "source-sync-state.json", "--server", url or self.server.url]
        return self.run(ARGS.bin / "thoughts-publish-sources", *arguments, *paths, check=check)

    def app(self, answer, acknowledged="", check=True):
        path = self.root / "answer.json"
        path.write_text(json.dumps(answer))
        result = self.run(ARGS.bin / "foldermovescheck", self.docs, self.state, self.data, path, *([acknowledged] if acknowledged else []), check=check)
        return json.loads(result.stdout)

    def catalogue(self):
        return self.server.request("GET", "/v1/library/projects", token=APP_TOKEN)

    def publish(self, **options):
        self.run(ARGS.bin / "thoughts-publish-sources", "generate-manifest", "--docs-root", self.docs, "--output", self.data / "source-manifest.json")
        return self.publisher(**options)

    def install(self, **options):
        return self.publisher("-m", "thoughts_server.source_reconciliation", "--through",
                              self.server.request("GET", "/v2/sync/state", token=APP_TOKEN)["source_frontier"], **options)

    def sync(self, read_only=None):
        """In the app's order: queued Project changes, the catalogue, sources out, sources in (which a read-only folder stops)."""
        results = []
        while pending := self.pending():
            change = {key: value for key, value in pending[0].items() if key not in ("local_path", "size_bytes")}
            if change["action"] == "import":
                self.server.upload(Path(pending[0]["local_path"]).read_bytes(), "application/pdf", token=APP_TOKEN)
                self.server.request("POST", "/v1/library/imports", token=APP_TOKEN, payload={
                    "document_id": change["document_id"], "filename": change["filename"], "object_sha256": change["sha256"]})
            try:
                answer = self.server.request("POST", "/v1/library/projects", payload=change, token=APP_TOKEN)
            except urllib.error.HTTPError as error:
                assert change["action"] == "add_source_folder" and error.code == 409, (change, error.read())
                self.run(ARGS.bin / "foldermovescheck", self.docs, "refused", change["operation_id"])
                break  # another device made the folder; the app asks again if it is still needed
            results.append(self.app(answer, change["operation_id"]))
        results.append(self.app(self.catalogue()))
        self.publish()
        if read_only:
            read_only.chmod(0o555)
        installed = self.install(check=not read_only)
        if read_only:
            read_only.chmod(0o755)
            assert installed.returncode != 0
        return results

    def pending(self):
        path = self.docs / ".thoughts/library-projects.json"
        return json.loads(path.read_text()).get("pending", []) if path.exists() else []

    def first_sync(self):
        self.app(self.catalogue())
        self.run(ARGS.bin / "thoughts-publish-sources", "generate-manifest", "--docs-root", self.docs, "--output", self.data / "source-manifest.json")
        self.install()
        self.sync()

    def write(self, path, content):
        target = self.docs / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(content)

    def read(self, path):
        return (self.docs / path).read_bytes()

    def bases(self):
        return json.loads((self.state / "source-publication.json").read_text())["bases"]

    def settled(self):
        """Everything here is the server's, and nothing waits."""
        heads, state = self.server.heads(), json.loads((self.state / "source-publication.json").read_text())
        assert "folder_move_leftovers" not in state and not state.get("conflicts") and not self.pending(), (state.get("folder_move_leftovers"), state.get("conflicts"), self.pending())
        wrong = {path: "missing" if not (self.docs / path).is_file() else "different" for path, head in heads.items()
                 if not path.startswith(".thoughts/projects/" + "e" * 8) and (not (self.docs / path).is_file() or sha(self.read(path)) != head["sha256"])}
        # Pages come with their own Sync; a .tex file of no LaTeX document is no source of a Markdown folder.
        wrong = {path: what for path, what in wrong.items() if not path.endswith((".html", OTHER + "/cross.tex"))}
        assert not wrong, wrong
        assert not [path for path in self.docs.glob(".thoughts/projects/*/*") if path.is_dir()], "a default folder is left"
        assert not [path for path in heads if "/default/" in path or "/documents/" in path], "a default folder on the server"


TESTS = {}


def test(function):
    TESTS[function.__name__] = function
    return function


@test
def every_edit(library, server, mac):
    """Offline edits of every kind, the server's migration, one Sync."""
    D = library.default
    both = "/tex/support/both.txt"  # in version 5 a folder's sources lie in its tex/ and markdown/ trees
    for path, content in ((D + both, b"one\ntwo\nthree\nfour\nfive\n"), (FIRST + both, b"one\ntwo\nthree\nfour\nfive\n"),
                          (D + "/gone.md", b"# Gone\n"), (D + "/gone-changed.md", b"# Gone\n")):
        server.edit(path, content)
    mac.first_sync()
    note, deep = mac.read(library.note), mac.read(library.deep)
    mac.write(library.note, note + b"\nA line written offline.\n")
    mac.write(library.deep, deep.replace(b"\\begin{document}\n", b"\\begin{document}\nWritten offline.\n"))
    mac.write(D + "/new.md", b"# New offline\n")
    mac.write(FIRST + both, b"ONE\ntwo\nthree\nfour\nfive\n")
    mac.write(D + both, b"one\ntwo\nthree\nfour\nFIVE\n")
    (mac.docs / D / "gone.md").unlink()
    (mac.docs / D / "gone-changed.md").unlink()
    (mac.docs / D / "paper.pdf").write_bytes((library.root / D / "paper.pdf").read_bytes())
    server.edit(D + "/gone-changed.md", b"# Changed on the phone\n")
    server.migrate()
    # The Mac may not publish before it has followed, also not one document.
    refused = mac.publisher(check=False)
    assert refused.returncode != 0 and "Sync the Library to follow" in refused.stdout + refused.stderr, refused.stderr
    # The second edited copy goes after the first. Stopped before it is in place, it still goes with its own base.
    answers = mac.sync(read_only=(mac.docs / (FIRST + both)).parent)
    waiting = json.loads((mac.state / "source-publication.json").read_text())["folder_move_leftovers"]["copies"]
    assert "replaces" in waiting[0], waiting
    assert answers[-1]["check"] == "follow" and Path(answers[-1]["backup"], "README.txt").is_file()
    heads = server.heads()
    assert FIRST + "/gone.md" not in heads, "the deletion was not sent"
    assert mac.read(FIRST + "/gone-changed.md") == b"# Changed on the phone\n", "a changed file was deleted"
    for _ in range(3):
        mac.sync()
    mac.settled()
    text = library.source(FIRST + "/notes/a.md")
    assert "A line written offline." in text and D not in text.replace("`" + D, ""), text
    assert "Written offline." in library.source(FIRST + "/latex/deep.tex")
    assert library.source(FIRST + "/new.md") == "# New offline\n"
    assert library.source(FIRST + both) == "ONE\ntwo\nthree\nfour\nFIVE\n"
    assert (mac.docs / FIRST / "paper.pdf").is_file()
    assert not (mac.docs / FIRST / "gone.md").exists()


@test
def lost_answer(library, server, mac):
    """A publication the server applied, sent again after the migration with the new paths."""
    mac.first_sync()
    mac.write(library.note, mac.read(library.note) + b"\nSent, answer lost.\n")
    LosesAnswer.target = server.url
    proxy = http.server.ThreadingHTTPServer(("127.0.0.1", 0), LosesAnswer)
    threading.Thread(target=proxy.serve_forever, daemon=True).start()
    failed = mac.publisher(url=f"http://127.0.0.1:{proxy.server_port}", check=False)
    proxy.shutdown()
    assert failed.returncode != 0
    assert "pending_publication" in json.loads((mac.state / "source-publication.json").read_text())
    assert "answer lost" in library.source(library.note)
    server.migrate()
    mac.sync()
    mac.sync()
    mac.settled()
    assert library.source(FIRST + "/notes/a.md").count("answer lost") == 1


@test
def edited_configuration(library, server, mac):
    """A version 5 configuration changed offline is never sent; its change is made again."""
    mac.first_sync()
    path = mac.docs / pc.manifest_path(APPS)
    value = json.loads(path.read_text())
    identity = value["documents"][1]["document_id"]
    value["documents"][1]["included"] = False
    value["document_names"][identity] = "Named offline"
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2) + "\n")
    server.migrate()
    mac.sync()
    mac.sync()
    mac.settled()
    now = library.value(APPS)
    assert now["schema_version"] == 6 and now["document_names"][identity] == "Named offline"
    assert [d["included"] for d in now["documents"] if d["document_id"] == identity] == [False]


@test
def made_offline(library, server, mac):
    """A Project, a PDF and a declared note made before the device knew of the migration."""
    mac.first_sync()
    key, pdf = "new:offline", mac.root / "chosen.pdf"
    pdf.write_bytes((library.root / library.default / "paper.pdf").read_bytes() + b"\n% another\n")
    catalogue = mac.docs / ".thoughts/library-projects.json"
    known = json.loads(catalogue.read_text())  # a Library without any version 6 Project, as this device knows it
    known["projects"] = [project for project in known["projects"] if project["id"] != DONE]
    catalogue.write_text(json.dumps(known))
    mac.run(ARGS.bin / "foldermovescheck", mac.docs, "create", key, "Made offline")
    mac.run(ARGS.bin / "foldermovescheck", mac.docs, "import", key, pdf)
    old = pc.default_folder(key)
    mac.write(old + "/idea.md", b"# Idea\n")
    path = mac.docs / pc.manifest_path(key)
    value = json.loads(path.read_text())  # what "Manage documents" does
    identity = str(uuid.uuid4())
    value["documents"].append({"document_id": identity, "source": {"folder_id": value["default_folder_id"], "path": "idea.md"},
                               "format": "markdown", "included": True})
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2) + "\n")
    server.migrate()
    for _ in range(3):
        mac.sync()
    mac.settled()
    now = library.value(key)
    folder = now["source_folders"][0]["path"]
    assert now["schema_version"] == 6 and folder.startswith("docs-made-offline-") and len(now["source_folders"]) == 1
    assert sorted(d["source"]["path"] for d in now["documents"])[0] == "idea.md" and len(now["documents"]) == 2, now["documents"]
    assert library.source(folder + "/idea.md") == "# Idea\n"
    assert [item.name for item in (mac.docs / folder).glob("*.pdf")] and not list((mac.docs / ".thoughts/project-imports").glob("*"))
    # Known now: the next one is version 6 from the start.
    mac.run(ARGS.bin / "foldermovescheck", mac.docs, "create", "new:next", "Next")
    assert (mac.docs / pc.project_manifest_path("new:next")).is_file() and not (mac.docs / pc.default_folder("new:next")).exists()
    mac.sync()
    mac.settled()


@test
def second_entry(library, server, mac):
    """A Project that had only a configuration: a note here, and another device's note by the old path."""
    mac.first_sync()
    mac.write(pc.default_folder(EMPTY) + "/mine.md", b"# Mine\n")
    server.migrate()
    first = mac.app(mac.catalogue())
    assert first["check"] == "follow"
    sent = server.edit(pc.default_folder(EMPTY) + "/theirs.md", b"# Theirs\n")
    folder = sent["path"].split("/")[0]
    moves = [move for move in mac.catalogue()["default_folder_moves"] if move["project_id"] == EMPTY]
    assert [move["new"] for move in moves] == [None, folder]
    for _ in range(3):
        mac.sync()
    mac.settled()
    assert library.source(folder + "/mine.md") == "# Mine\n" and mac.read(folder + "/theirs.md") == b"# Theirs\n"
    assert mac.app(mac.catalogue())["check"] == "nothing"


@test
def rollback(library, server, mac):
    """The server goes back: this Mac stops with everything in place, and goes on after a second migration."""
    mac.first_sync()
    report = server.migrate()
    mac.sync()
    mac.settled()
    mac.write(FIRST + "/notes/a.md", mac.read(FIRST + "/notes/a.md") + b"\nUnsent.\n")
    server.stop()
    library.rollback(report["backup"], **ROLLBACK)
    server.start()
    before = {path: path.read_bytes() for path in mac.docs.rglob("*") if path.is_file()}
    refused = mac.publisher(check=False)  # one document, before the app asked
    assert refused.returncode != 0 and "undid" in refused.stdout + refused.stderr, refused.stderr
    answer = mac.app(mac.catalogue())
    assert answer["check"] == "undone" and answer["unsent"] == [FIRST + "/notes/a.md"], answer
    for command in (lambda: mac.publisher(check=False), lambda: mac.install(check=False)):
        refused = command()
        assert refused.returncode != 0 and "undid" in refused.stdout + refused.stderr, refused.stderr
    assert before == {path: path.read_bytes() for path in mac.docs.rglob("*") if path.is_file()}
    server.migrate()
    mac.sync()
    mac.sync()
    mac.settled()
    assert "Unsent." in library.source(FIRST + "/notes/a.md")


ROLLBACK = {"allow_devices": ("mac", "phone"), "discard_later_changes": True}


def main():
    failed = []
    for name, function in TESTS.items():
        if ARGS.only and ARGS.only != name:
            continue
        workspace = Path(tempfile.mkdtemp(prefix="ofk-moves-")).resolve()
        library = Library(workspace).populate()
        server = Server(library, workspace)
        try:
            server.start()
            function(library, server, Mac(server, workspace))
            print("PASS", name, flush=True)
        except Exception:
            failed.append(name)
            print("FAIL", name, flush=True)
            for frame in traceback.extract_tb(sys.exc_info()[2]):
                if frame.filename == __file__:
                    print(f"  {frame.lineno}: {frame.line}")
            print("  ", sys.exc_info()[1], flush=True)
        finally:
            server.stop()
            library.database.close()
            if ARGS.keep:
                print("kept", workspace)
            else:
                shutil.rmtree(workspace, ignore_errors=True)
    print(f"{len(TESTS) - len(failed)}/{len(TESTS)} passed" if not ARGS.only else "")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
