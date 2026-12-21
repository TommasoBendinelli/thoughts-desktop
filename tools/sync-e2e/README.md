# End-to-end Sync harness

Runs Thoughts' real Sync against a disposable Fedora test instance (a second
thoughts-server on port 8443 of the server machine, see `deploy/fedora/TESTING.md`
in thoughts-server). Every stage resets that instance first; production is never
contacted.

```bash
tools/sync-e2e/run_all.py                      # every stage
tools/sync-e2e/run_all.py --stage 4            # one stage
```

To test a server change, stage it on Fedora (`thoughts-test-environment update`) first.

| Stage | What it checks |
| --- | --- |
| 1 | A Project published from another device builds its PDF and Project reading. |
| 2 | A rebuild republishes the Project reading with the new PDF. |
| 3 | A Project with an unbuilt document and an imported PDF pinned to an older copy still republishes its reading on every rebuild. |
| 4 | The desktop's own Sync engine (`autotests/syncdriver.cpp`) against another device: new Project, merged edits, conflicts on two files resolved as Keep this computer's version and Keep the server's version, a saved hand merge, added/renamed/deleted files on both sides, the rebuilt PDF and reading reaching the Mac, and repeated Syncs that change nothing. |

The Mac side is `build-thoughts/bin/thoughts-sync-driver`, built by
`run_all.py`. It runs with a private `HOME`, refuses to start if any Thoughts
state location or the docs root is outside it, and refuses any server other
than the test instance. Android is the desktop build's native publisher
(`build-thoughts/bin/thoughts-publish-sources`, also built by `run_all.py`)
working on its own copy of the files.

Requirements: `THOUGHTS_E2E_TEST_HOST` set to the SSH destination (`user@host`)
of the server machine, whose account can run the test instance's password-free
`thoughts-test-environment` actions, and a desktop build in `build-thoughts`
(or `THOUGHTS_DESKTOP_BUILD`). `NINJA` names the ninja to build with when it is
not on `PATH`.

## Proposal to active PDF

The [244-document benchmark](proposal-benchmark.md) records the test setup,
the revisions used and the individual save-to-PDF times.

Run `benchmark_proposals.py` on macOS after building `thoughtsctl`,
`thoughts-publish-sources` and `thoughts-sync-driver`. Use the same isolated
instance as the other stages and run one test at a time. The script needs
`pdftotext` and the test host setting above.

```sh
python3 tools/sync-e2e/benchmark_proposals.py --samples 5 --siblings 0 --background 243
```

The test creates a disposable 12-page LaTeX document, then creates and
revises a proposal through the built CLI. The Mac command socket in the
test home routes the requested scope to the real desktop sync driver.
Preflight reports current sources after the initial seed sync. The timer
runs from the source file write to the active generation's symlink timestamp.
Each sample checks the PDF against the server digest and extracts the new
text. This measures availability to the reader. Window painting, model
response time, and time spent before the write are outside the interval.

For a comparison, copy the previous CLI to `bin/thoughtsctl-before` in the
build directory, stage the matching server revision on the disposable host
and pass `--baseline --samples 3` in place of `--samples 5`. This exercises
full delivery, checking for the new publication every 200 ms when another
Sync is needed. Use the same fixture
size in both runs. The new path must fetch the changed document in one
Sync. With background documents it must also reuse verified inputs on
later iterations. The harness can retry initial setup until the complete
library is active. Each measured edit runs once. Each run resets the test
database before and after use.
