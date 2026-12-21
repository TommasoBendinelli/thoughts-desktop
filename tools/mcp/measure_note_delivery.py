#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Measure a real series from existing receipts. Never claim, send, open or acknowledge a note."""
import argparse
import datetime as dt
import json
import uuid

import agent_notes


def measure(question, answers, device):
    """All timestamps come from the same server. Do not substitute another device's receipt."""
    def instant(value):
        timestamp = dt.datetime.fromisoformat(value.replace("Z", "+00:00"))
        if timestamp.tzinfo is None:
            raise ValueError("Missing time zone on a server timestamp")
        return timestamp

    if not answers or len({note["note_id"] for note in [question, *answers]}) != len(answers) + 1:
        raise ValueError("Provide a question and distinct answer notes in reading order")
    start = instant(question["created_at"])
    receipts = []
    parts = []
    for number, note in enumerate(answers, start=1):
        created = instant(note["created_at"])
        candidates = [item["delivered_at"] for item in note.get("deliveries") or []
                      if item.get("device_id") == device and item.get("delivered_at")]
        if note.get("delivered_device_id") == device and note.get("delivered_at"):
            candidates.append(note["delivered_at"])
        if not candidates:
            raise ValueError(f"Part {number} has no confirmed delivery to the requested phone")
        receipt = min(map(instant, candidates))
        if not start <= created <= receipt:
            raise ValueError(f"Part {number} has inconsistent timestamps")
        receipts.append(receipt)
        parts.append(dict(part=number, elapsed_s=round((receipt-start).total_seconds(), 3),
                          delivery_s=round((receipt-created).total_seconds(), 3)))
    return dict(first_part_s=parts[0]["elapsed_s"], first_arrival_s=round((min(receipts)-start).total_seconds(), 3),
                complete_s=round((max(receipts)-start).total_seconds(), 3), parts=parts)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--device", required=True, help="Exact phone device ID from a delivery receipt")
    parser.add_argument("question", type=uuid.UUID)
    parser.add_argument("parts", nargs="+", type=uuid.UUID, help="All answer note IDs, in reading order")
    args = parser.parse_args()
    client = agent_notes.default_client()

    def read(note_id):
        result = client.get_note(str(note_id))
        return result.get("note", result)

    try:
        print(json.dumps(measure(read(args.question), [read(part) for part in args.parts], args.device), indent=2))
    except (ValueError, agent_notes.AgentNoteError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
