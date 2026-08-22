# RETURN.md — solo re-entry guide

Written 2026-08-21 for a return several weeks later, assuming only this
document, this repo, and the two MacBooks.  Section 3 was re-verified
green on 2026-08-21 (clean rebuild from nothing).  The long-form
narrative and decision history live in `NOTES.md`; the full two-machine
procedure (bridge bring-up, addresses, copying, permissions) is
`docs/two-macs.md`.  This file is the distilled "start here".

## 1. What this project is

`aligned` captures camera frames on two Macs **simultaneously** and
proves it: MA (this Mac) runs the conductor `ba`, MB runs the follower
`bb` over a Thunderbolt/USB4 bridge cable (link-local 169.254.x.y).
They agree on a clock (probe fits: best RTT 273 µs, ~20 µs fit
residual), capture NV12 frames on both sides in preallocated slabs, map
MB's timestamps into MA's clock domain, and keep a **reservoir of the
best-matched frame pairs across every trial** (pairs within
`--tight-us`, default 2000 µs).  The output of a run is a
`run-*/pairs/` directory: two slabs, metadata CSVs, and `pairs.csv`.
It is the temporal-alignment testbed whose findings feed the multiview
rig project (see `3d-multiview/ALIGNED_ASSESSMENT.md`).

## 2. Exact state as of 2026-08-21

Verified today (works):

- Clean rebuild from scratch compiles with zero warnings under
  `-Werror`; all 7 host-side suites pass (`make test`: clock, e2e,
  match, proto, source, store, apps_e2e).
- `make dist` builds the three universal (arm64+x86_64) binaries for
  MB: `bb`, `camera_smoke`, `aligned-light`.
- `camera_smoke` compiles (running it needs the camera; not run today).

State of the science (from NOTES.md, unchanged since the last session):

- The first real two-Mac run happened and the whole path worked
  end-to-end, BUT MA's camera ran at 23.12 fps against MB's 29.99, so
  the phase swept and only 47 pairs landed within 2 ms (12.2% — exactly
  the arithmetic of a sweeping phase).  **No run has been done with the
  cameras at matching rates.**  That run is the point of the project.
- Cross-trial aggregation (the reservoir) was built after that run:
  verified against synthetic cameras, never against real hardware.
- Why MA's camera flips between 29.98 and 23.12 fps across launches is
  unknown; lighting alone was ruled out; **macOS Reactions/video
  effects are enabled on this machine and are the untested prime
  suspect.**
- Untested: whether restarting a capture session re-seeds sensor phase
  (needs matching rates first); the per-machine calibration bias
  (defaults to 0); sustained cable bandwidth (13.8 MB/s needed; 500
  frames/trial streamed fine but was never measured).

Since 2026-08-22 this repo has a git remote: `origin` is
github.com/sanya-shopper/3d-aligned, with `main` pushed there.

## 3. Rebuild and test (verified 2026-08-21)

Binaries go to `~/Claude/Projects/_buildoutput/3d-aligned/` (the
`$BUILD` below), never into the repo; deleting that tree is always safe.

    cd ~/Claude/Projects/3d-aligned
    BUILD=~/Claude/Projects/_buildoutput/3d-aligned
    make            # library + apps + tests (zero warnings, -Werror)
    make test       # 7 suites, all "ok"
    make dist       # universal bb + camera_smoke + aligned-light in $BUILD/dist
    make test-camera   # REAL camera smoke on this Mac; prompts for access

## 4. THE next experiment: matched-rate two-Mac run

This is NOTES.md "Where to pick up", spelled out.  Goal: both cameras at
the same rate, then the first real run through the aggregating conductor.

### Step 1 — kill the camera-rate mismatch (do this before anything else)

On **BOTH** Macs:

1. Start a camera consumer so the control appears: on MA
   `make test-camera`, on MB `~/camera_smoke` (re-copy it first — see
   step 2 — the one on MB is stale).
2. While the camera is live, open Control Center → **Video Effects**
   and turn OFF Reactions and every other effect.  (The Video Effects
   tile only shows while some app is using the camera.)
3. Re-run camera_smoke and read the `achieved rate : X fps` line.

Expected outcome: both Macs report ~29.9x fps, within 1% of each other
(1% is also the conductor's own warning threshold).  If a machine still
sits near 23 fps: add light — run `$BUILD/dist/aligned-light` (the
screen-as-lamp; measured +23–51% LuxLevel) and re-check; camera_smoke's
failure text lists the remaining suspects.  Record the achieved rate of
each machine, with lighting conditions and effects state, in a dated
entry in NOTES.md.  Do not proceed until the rates agree — with
mismatched rates the run only reproduces the sweep result already
recorded.

### Step 2 — refresh MB (the stale-dist trap)

`bb` and `camera_smoke` changed since the binaries now sitting on MB
were copied; a mixed-commit pair can handshake-fail or silently
mismatch.  On MA:

    make dist
    scp $BUILD/dist/bb $BUILD/dist/camera_smoke $BUILD/dist/aligned-light \
        you@169.254.x.y:~/
    ssh you@169.254.x.y 'chmod +x ~/bb ~/camera_smoke ~/aligned-light'

(AirDrop route and bridge bring-up: docs/two-macs.md §2; find MB's
address there too.)

### Step 3 — the run

On MB:            `~/bb --host <MA's 169.254 address>`
On MA:            `$BUILD/ba --want 400 --time-budget-sec 300 --root ~/aligned-runs`

Expected outcomes:

- Rates agree: tight yield far above the 12% sweep yield; the report
  ends with "target reached" well inside the budget, and phase nudging
  (which needs matching rates) finally becomes observable across
  trials.  Roughly 1–2 trials, not 7–8.
- Rates still disagree: ~12% tight yield per trial, 7–8 trials to reach
  400 — the reservoir aggregating across sweep crossings, its first
  hardware validation.  That is still a result: record it as such.
- Either way this is the first hardware exercise of cross-trial
  aggregation: check `pairs/pairs.csv`'s trial column shows pairs
  drawn from multiple trials, and that `run.txt` says why the run
  stopped.

Record in NOTES.md (dated entry + update its "What is *not* verified"
list): both cameras' per-trial achieved rates as printed by ba, the
final report block (pairs, within-tight count, mean |delta|, trials,
stop reason), and the run directory path.  Inspect pairs with
`$BUILD/aligned-dump --list <pairs-dir>` / `--extract` (two PGM files
per pair — eyeball that they really are the same instant).

## 5. Known traps

- **Reactions/video effects**: enabled on MA, prime suspect for the
  23 fps lock-in; the Control Center tile is only visible while the
  camera is in use.  Check BOTH machines every session — an OS update
  can re-enable effects.
- **Stale binaries on MB** (NOTES step 3): MB never updates itself.
  Re-copy `$BUILD/dist/*` after ANY rebuild, and always from `dist/`
  — plain `$BUILD/bb` is single-arch and can die with "bad CPU type"
  on the other machine (docs/two-macs.md §Troubleshooting).
- **Binaries are NOT in `./build/` anymore**: everything builds into
  `~/Claude/Projects/_buildoutput/3d-aligned/` (docs updated 2026-08-21;
  older shell history will have the dead paths).
- **macOS enforces a rate ceiling but no floor**: a dim scene silently
  drops fps via auto-exposure.  `aligned-light` exists precisely for
  this; camera_smoke fails loudly if the achieved rate is >10% off.
- **Camera permission on MB** hangs off the ad-hoc code-signature
  identifier, which is stable across re-copies — if macOS re-prompts or
  silently denies, see docs/two-macs.md on the privacy grant.
- **Remote added 2026-08-22**: `origin` is
  github.com/sanya-shopper/3d-aligned — earlier notes saying "no
  remote, nothing to push" predate it.  Push after committing.  (The
  sibling repos 3d-multiview and sensor-esp32 have remotes too.)
- **Replay ≠ live** for any cross-project comparison: quoting this
  project's numbers into `3d-multiview` discussions, note pairs here
  are capture-timestamp pairs over a wired bridge, not arrival pairs.
