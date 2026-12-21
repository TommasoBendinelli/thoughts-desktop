# Agent note delivery to a phone

On 17 December 2026, the phone stored the first answer **22.95 seconds** after Thoughts recorded a new question. All five answers arrived within **127.10 seconds**. The question itself was a separate note and is excluded from the answer count.

## Phone receipts

Both series used Claude Code with the same model and phone. The two questions were on different topics. The series differed in difficulty, context and length, so the comparison does not isolate the code change.

| Answer part | Earlier exchange (s) | New exchange (s) | New note creation to phone (s) |
| --- | ---: | ---: | ---: |
| 1 | 209.050 | 22.947 | 0.486 |
| 2 | 224.554 | 54.159 | 0.438 |
| 3 | 240.214 | 83.588 | 0.432 |
| 4 | 256.732 | 108.556 | 0.572 |
| 5 | 299.968 | 127.099 | 0.647 |

Each elapsed time starts at the server's creation timestamp for the question. The endpoint is the server's receipt from the same phone storing the part. The last receipt across all five parts determines completion. This excludes opening or reading the notes.

The earlier question came from the phone. For the new run a desktop client created a new question in Thoughts and passed its ID through the direct monitor pipe to a prepared Claude Code session via standard input. A restricted tool adapter exposed that question, note preview and publication. It supplied the relevant study material and limited the answer to five parts, one at a time. This measured a real model response and phone delivery, with the usual phone upload, session selection, claim and interactive notification handling outside the timed path. The normal desktop waker and production services were unchanged.

The model read the new question about 2.3 seconds after creation. It made eight previews, revising parts 2, 3 and 4 before sending. Part 4 needed a width correction. All five publications used the final preview ID. Each arrived with a link to the source document and a matching image digest. Chromium ran on the server because the Mac workspace could not launch Chrome. Rendering and its network round trips are included.

## Same-content check

The same five approved Markdown drafts were replayed with the original adapter and the updated adapter, alternating version order. Both used the same renderer on the server and a local test receiver. No further notes went to the phone. The timer below starts after preview, at the call to publish. It excludes model time, reading the preview and real phone delivery.

| Publish path | Median per note (s) | Total for five (s) |
| --- | ---: | ---: |
| Render the supplied content again | 1.496 | 7.468 |
| Reuse the checked preview | 0.013 | 0.059 |

Both paths produced the original image bytes and link targets. The saved rendering time alone accounts for about 7.4 seconds across the series. The new workflow also avoids generating the same Markdown twice and allows reading part 1 while the model works on later parts.

## Measure an existing exchange

Use the exact phone ID and list all answer note IDs in reading order, including any that arrived late. The following command only reads existing receipts. It fails when the selected phone has no receipt for a part.

```sh
python3 tools/mcp/measure_note_delivery.py --device "$PHONE" "$QUESTION" "$PART1" "$PART2" "$PART3" "$PART4" "$PART5"
```

The workflow is the `publish_note` tool and the direct monitor pipe of `thoughts-watch-replies --direct`. Validation covered 120 waker tests, 86 default note tests, three additional Chromium tests on the server and a receipt calculation test. The optional background polling load test was skipped.
