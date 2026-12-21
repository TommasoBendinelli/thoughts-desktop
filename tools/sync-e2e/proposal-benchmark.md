# Proposal delivery benchmark

The updated Mac client and server reduced median time from a saved proposal to an active PDF by **8.16 seconds (42%)** in this test. All 13 active PDFs contained the expected text and matched the corresponding server SHA-256 digest.

| Version | Runs | Median (s) | Range (s) | Median wait before sync (s) |
| --- | ---: | ---: | ---: | ---: |
| Original | 3 | 19.54 | 19.28–27.14 | 10.02 |
| First optimization | 5 | 14.50 | 12.52–16.04 | 1.01 |
| Updated | 5 | 11.38 | 10.81–14.36 | 1.01 |

The first proposal took 27.14 seconds originally and 14.36 seconds on the final build. All five updated samples reached the reader in one sync. Each revision reused 243 unchanged PDF inputs and compiled the changed document once.

## What was measured

The comparison ran on 17 December 2026.

| Version | Desktop | Server | Behavior |
| --- | --- | --- | --- |
| Original | `9897f1460` | `eff489c` | Ten-second wait and full sync. The driver from `d9806d0d6` exercised the original full-sync path. |
| First optimization | `d9806d0d6` | `67083e5` | One-second wait, document sync that waits for the build, and reuse of unchanged server inputs. |
| Updated | `8ef2ff209` | `67083e5` | The initial document check verifies just the target PDF and its dependencies. The final check still verifies the complete library before activating changes. |

The isolated Fedora service built the same fixture for each version. It contained a 12-page LaTeX article with equations and 243 short Markdown documents in nine other projects. The first sample created a proposal. Each later sample revised it to insert a different text marker. Each run includes the delay for grouping consecutive edits.

The timer starts when the CLI writes the source file and ends when the Mac activates the new reader generation. The test checks the server hash and extracts the marker with `pdftotext`. The timer excludes initial library setup, preflight, model response time and window painting.

The benchmark uses the real proposal CLI, publisher, native server renderer and desktop sync engine. A private test socket dispatches requests to the driver in place of an interactive application window. For the original client, the harness checks for publication every 200 ms if the first sync finishes with the old PDF, then starts another sync. The updated client requests document sync and waits for the resulting PDF. See the [reproduction steps](README.md#proposal-to-active-pdf).

## Measurements in seconds

Workspace and rendering times are included in server build time. The total includes all client and server work on the path to activation. Reuse counts refer to unchanged input PDFs carried over from the preceding build.

| Version | Run | Wait | Workspace | Renderer | Server build | PDFs reused | Syncs | Total |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Original | 1 | 10.016 | 0.310 | 2.124 | 2.947 | 0 | 2 | 27.141 |
| Original | 2 | 10.011 | 0.322 | 1.724 | 2.641 | 0 | 1 | 19.541 |
| Original | 3 | 10.016 | 0.338 | 1.669 | 2.684 | 0 | 1 | 19.281 |
| First optimization | 1 | 1.027 | 0.144 | 1.940 | 2.270 | 0 | 1 | 14.503 |
| First optimization | 2 | 1.015 | 0.142 | 1.573 | 1.859 | 243 | 1 | 12.524 |
| First optimization | 3 | 1.014 | 0.305 | 1.669 | 2.160 | 243 | 1 | 14.329 |
| First optimization | 4 | 1.008 | 0.243 | 1.716 | 2.290 | 243 | 1 | 16.035 |
| First optimization | 5 | 1.014 | 0.253 | 1.651 | 2.286 | 243 | 1 | 14.942 |
| Updated | 1 | 1.016 | 0.288 | 2.165 | 2.793 | 0 | 1 | 14.362 |
| Updated | 2 | 1.014 | 0.233 | 1.711 | 2.290 | 243 | 1 | 11.447 |
| Updated | 3 | 1.011 | 0.291 | 1.615 | 2.262 | 243 | 1 | 10.807 |
| Updated | 4 | 1.007 | 0.257 | 1.633 | 2.202 | 243 | 1 | 11.381 |
| Updated | 5 | 1.012 | 0.248 | 1.713 | 2.339 | 243 | 1 | 11.238 |

## Limits

The fixture matches the linked document count seen in the incident. Its background documents are small, and the test server has its own network route and workload. Results describe this experiment. A busy server, larger documents, multiple pending edits or a shared input can take longer. When the CLI cannot identify a single PDF it requests a full sync.

## Validation

All 61 selected server tests, eight native desktop test suites, 18 targeted reader and sync tests, and 11 proposal tests passed. The rapid-edit grouping test failed once and passed on the full rerun and in three more repetitions.

Two broader checks had outstanding failures.

- The desktop adapter rerun passed 44 of 46 tests. The same two failures reproduced with the original CLI in `test_levels_file_only_on_init` and `test_linked_card_move_over_stdio_with_real_cli`.
- A ninth native suite, `desktopsyncstoretest`, reported 35 passes and nine failures. macOS could not start the filesystem event stream for the affected tests. The stream also failed in a separate temporary directory. The object verification and persistence test passed. This leaves automatic file-event handling unverified in this environment.

An additional setup attempt stopped before any timed edit because the Mac did not activate the initial library. The harness now checks for all 244 PDFs and can retry initial setup. The final setup needed one retry when the library response differed from the approved plan. No timed proposal was discarded or retried. Each benchmark run ended with a test database reset and zero operations and entities.
