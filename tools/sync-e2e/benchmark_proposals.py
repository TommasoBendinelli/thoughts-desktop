#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Time real CLI proposal saves through activation by the isolated Sync driver.

The test socket replaces the window's command dispatcher. The old full Sync
needs a second pass when the PDF is published. The new document Sync must
activate the PDF on the first pass. Run only against the idle test instance.
"""
import argparse
import hashlib
import json
import os
import socket
import subprocess
import tempfile
import threading
import time
import uuid
from pathlib import Path

import harness


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def seed(mac, api, siblings, background):
    project = harness.Project(mac.docs, "new:" + str(uuid.uuid4()), source="tex/source/example.tex",
                              output="harness_example.pdf")
    body = (r"\documentclass{article}" + "\n" + r"\begin{document}" + "\nOriginal line.\n"
            + ("\n" + ("A short example with a formula $2^n$. " * 65) + r"\newpage" + "\n") * 11
            + "Final page.\n" + r"\end{document}" + "\n")
    project.write(body)
    manifest = json.loads(project.manifest_path.read_text())
    manifest["documents"][0]["format"] = "latex"
    manifest["rendering"][project.document_id] = {"output": project.output}
    project.manifest_path.write_text(json.dumps(manifest) + "\n")
    for n in range(siblings):
        name = f"markdown/source/other{n}.md"
        project.declare_markdown(name, f"Other {n}")
        (mac.docs / project.owner / name).parent.mkdir(parents=True, exist_ok=True)
        (mac.docs / project.owner / name).write_text(f"# Other {n}\n\nIndependent document.\n")
    # Background PDFs live in other Projects. A change in the benchmark
    # source cannot invalidate the other Projects' source inputs.
    for start in range(0, background, 27):
        group = harness.Project(mac.docs, "new:" + str(uuid.uuid4()), owner=f"docs-group{start}",
                                source="markdown/source/first.md", output=f"group{start}_first.pdf")
        group.write(f"# Background group {start}\n\nIndependent source.\n")
        data = json.loads(group.manifest_path.read_text())
        data["name"] = f"Background group {start}"
        group.manifest_path.write_text(json.dumps(data) + "\n")
        for n in range(start + 1, min(start + 27, background)):
            name = f"markdown/source/note{n}.md"
            group.declare_markdown(name, f"Note {n}")
            (mac.docs / group.owner / name).write_text(f"# Note {n}\n\nAn independent document.\n")
    initial = mac.sync()
    if initial["state"] != "succeeded":
        raise RuntimeError(initial["message"] + initial["details"][-1000:])

    def published():
        records = api.library().get("publications", [])
        return len(records) == siblings + background + 1 and any(p["filename"] == project.output for p in records)

    harness.wait_for("initial build", published, timeout=600, interval=2)
    # Publication can precede the end of background work on a large
    # fixture. Allow the initial reader plan to settle before timing any
    # proposals. Never retry a measured delivery here.
    for attempt in range(4):
        if attempt:
            time.sleep(5 * attempt)
        setup = mac.sync()
        if setup["state"] == "succeeded" and len(setup["pdfs"]) == siblings + background + 1 and project.output in setup["pdfs"]:
            break
        print("Seed activation incomplete:", setup["state"], len(setup["pdfs"]), setup["message"], setup["details"][-500:], flush=True)
    else:
        raise RuntimeError("Initial sync did not activate the entire test library")
    return project


def sample(mac, api, project, ctl, number, previous, conversation, baseline):
    home = mac.home
    sock = home / "Library/Application Support/Thoughts/thoughts-command.sock"
    sock.parent.mkdir(parents=True, exist_ok=True)
    sock.unlink(missing_ok=True)
    pdf = mac.docs / "current_pdfs" / project.output
    old_hash = digest(pdf)
    marker = f"Sample{number}ready"
    source = project.source_path
    request = dict(request_id=str(uuid.uuid4()), conversation_id=conversation, source=str(source),
                   expected_source_sha256=digest(source), replacement=marker + ".", explanation="Test revision.")
    if previous:
        request["proposal_id"] = previous
    else:
        request.update(start_line=3, end_line=3)
    cmd = "revise-proposal" if previous else "create-proposal"
    env = {**os.environ, "HOME": str(home), "CFFIXED_USER_HOME": str(home), "THOUGHTS_HOME": str(mac.docs),
           "THOUGHTS_SERVER_URL": mac.base_url, "THOUGHTS_PROPOSAL_SYNC": "1"}
    operation_id = str(uuid.uuid4())
    delivery = {}
    arrived = threading.Event()
    done = threading.Event()
    stopped = threading.Event()

    def dispatch():
        while not stopped.is_set():
            try:
                client, _ = listener.accept()
            except TimeoutError:
                continue
            with client:
                data = json.loads(client.makefile("rb").readline())
                if data["command"] == "sources-current":
                    answer = {"current": True}
                else:
                    if data["command"] == "sync":
                        delivery.update(start=time.time(), target=data.get("target", ""))
                        arrived.set()
                    answer = dict(accepted=True, operation_id=operation_id, terminal=done.is_set(),
                                  state="succeeded" if done.is_set() else "running")
                    if done.is_set():
                        stopped.set()
                client.sendall(json.dumps(answer).encode() + b"\n")

    with socket.socket(socket.AF_UNIX) as listener:
        listener.bind(str(sock))
        listener.listen()
        listener.settimeout(0.25)
        thread = threading.Thread(target=dispatch, daemon=True)
        thread.start()
        try:
            output = subprocess.run([ctl, cmd, "--json", "--timeout", "90"], input=json.dumps(request),
                                    capture_output=True, text=True, timeout=100, env=env)
            if output.returncode:
                raise RuntimeError(output.stdout[:500] + output.stderr[-500:])
            result = json.loads(output.stdout)
            assert result["sync_after"] == "scheduled"
            saved = source.stat().st_mtime_ns / 1e9
            if not arrived.wait(25):
                raise RuntimeError("No scheduled delivery")
            target = delivery["target"]
            print("Delivery", target or "all", "after", round(delivery["start"] - saved, 3), flush=True)
            assert target == ("" if baseline else project.output), (target, project.output)
            info = mac.sync() if not target else mac._run("sync", "--target", target, timeout=150)
            done.set()
            if info["state"] != "succeeded":
                raise RuntimeError(info["message"] + info["details"][-1300:])
            passes = 1
            if baseline and digest(pdf) == old_hash:
                harness.wait_for("new publication", lambda: any(
                    p["filename"] == project.output and p["sha256"] != old_hash
                    for p in api.library()["publications"]), timeout=120, interval=0.2)
                info = mac.sync()
                passes += 1
            # The active generation is installed by atomic symlink replacement.
            activated = (mac.docs / "current_pdfs").lstat().st_mtime_ns / 1e9
            new_hash = digest(pdf)
            assert new_hash != old_hash and info["pdfs"][project.output] == new_hash, info["details"][-1100:]
            assert marker in subprocess.check_output(["pdftotext", str(pdf), "-"]).decode()
            publication = next(p for p in api.library()["publications"] if p["filename"] == project.output)
            assert new_hash == publication["sha256"]
            build = api.request("GET", "/v1/builds/" + publication["build_id"])
            assert saved <= delivery["start"] <= activated <= time.time()
            record = {"sample": number, "target": target or "all", "passes": passes,
                      "queue_s": round(delivery["start"] - saved, 3), "save_to_pdf_s": round(activated - saved, 3),
                      "verified_text": marker, "build_ms": build["result"].get("timings_ms"),
                      "summary": build["result"].get("build_summary")}
            print(json.dumps(record), flush=True)
            return result["proposal_id"], record
        finally:
            done.set()
            thread.join(3)
            stopped.set()
            thread.join(1)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", action="store_true", help="Use a saved pre-change thoughtsctl-before executable")
    parser.add_argument("--samples", type=int, default=3)
    parser.add_argument("--background", type=int, default=0, help="Documents in separate, independent projects")
    parser.add_argument("--siblings", type=int, default=2)
    args = parser.parse_args()
    ctl = harness.DESKTOP_BUILD / "bin" / ("thoughtsctl-before" if args.baseline else "thoughtsctl")
    assert ctl.is_file()
    status = harness.control("status")
    assert status["database"] == "thoughts_test" and status["operations"] == status["entities"] == 0
    credentials = json.loads(subprocess.check_output(["ssh", "-o", "BatchMode=yes", harness.TEST_HOST,
                             f"sudo -n {harness.TEST_CONTROL} credentials"]))
    url = credentials["base_url"]
    assert url.rstrip("/") == status["url"].rstrip("/") and url.rstrip("/").endswith(":8443")
    devices = credentials["devices"]
    api = harness.Api(url, devices[harness.MAC])
    workspace = Path(tempfile.mkdtemp(prefix="p-", dir="/tmp")).resolve()
    try:
        harness.control("reset")
        mac = harness.MacDesktop(workspace, url, devices[harness.MAC], devices[harness.MAC_SOURCE])
        print("Seeding test library", flush=True)
        project = seed(mac, api, args.siblings, args.background)
        print(f"Active library contains {args.siblings + args.background + 1} documents.", flush=True)
        previous = None
        conversation = str(uuid.uuid4())
        for number in range(1, args.samples + 1):
            previous, record = sample(mac, api, project, ctl, number, previous, conversation, args.baseline)
            if not args.baseline and number >= 2 and args.background:
                assert record["summary"]["workspace_publications"].get("reused_files", 0) > 0, "No PDF inputs reused"
    finally:
        harness.remove_tree(workspace)
        clean = harness.control("reset")
        assert clean["database"] == "thoughts_test" and clean["operations"] == clean["entities"] == 0
        print("Test instance reset and empty.", flush=True)


if __name__ == "__main__":
    main()
