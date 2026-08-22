# Project Notes — `aligned`

Running log of context from working sessions. Newest session at the bottom.
Each entry records: what was asked, what was decided, what was done, and any
open questions. The goal is that a future session (human or agent) can pick up
from this file alone.

## Conventions

- **Dates are absolute** (YYYY-MM-DD), never "yesterday" / "last week".
- **Decisions** get their own bullet and say *why*, not just *what*.
- **Open questions** stay listed until answered, then move to Decisions.
- This file is source, not output: it is committed and kept current as we go.

## Project summary

`aligned` is a small, reusable, portable C99 library for **temporally aligning
camera frames captured on two different Macs**.

Two MacBooks — `MA` and `MB` — are joined by a USB-C cable. Each runs a small
binary that embeds the library: `BA` on MA, `BB` on MB. `BA` is the conductor.
It starts first, waits for `BB` to connect, then drives repeated capture
trials. Both machines grab frames from their onboard cameras; MB streams its
frames to MA over the wire; MA stores both sides and pairs them by its best
estimate of **when photons hit each sensor**, not when the frame was delivered.

The library maximizes the number of near-simultaneous frame pairs, culls MB
frames with no plausible MA partner, repeats the experiment to try to improve
the count, reports where the matched pairs live and how many there are, and
exposes a small reader API so another app can iterate the pairs.

This project is **independent of every other project in `Projects/`**. Nothing
here should depend on, or be depended on by, sibling repos.

## Decisions

| Date | Decision | Rationale |
|------|----------|-----------|
| 2026-08-06 | Fresh git repo initialized in `/Users/thv/Claude/Projects/aligned` (the directory has since been renamed `3d-aligned`) | Requested at session start; work should be versioned from the first commit. |
| 2026-08-06 | Chat context tracked in `NOTES.md` at repo root | Keeps session context durable and reviewable in git history rather than living only in a conversation. |
| 2026-08-06 | **Transport: TCP over whatever network interface the cable produces**, behind an `aligned_transport` vtable, with a `socketpair` backend for tests | A Mac-to-Mac USB-C cable surfaces as a network interface either way, so sockets are the natural API. **Corrected later the same day** — see the 2026-08-06 hardware finding below; the original rationale for this decision was wrong even though the decision itself was right. |
| 2026-08-06 | Operator-facing interface hints key off a **self-assigned `169.254.x.y` address**, not the interface name | The NCM peer link appears as an ordinary `enN` with nothing in its name identifying it as the cable, so name matching (`bridge*`) missed the interface that actually worked. A self-assigned address is the real signature of two machines wired together with no DHCP between them. |
| 2026-08-06 | **Capture lives outside the core**: pure C99 library exposes a frame-source vtable; the AVFoundation backend is a thin Objective-C file compiled into `BA`/`BB` only | AVFoundation is Objective-C, so it cannot live inside a portable C99 core. Keeping it in the binaries preserves the library's portability claim and lets tests substitute a synthetic source. |
| 2026-08-06 | **Default payload: raw NV12 640x480** (460 800 B/frame; 500 frames ≈ 230 MB/side) | Chosen for byte-exact determinism and no codec dependency. The library itself stays format-agnostic — frames are opaque bytes plus metadata — so this is only what `BA`/`BB` request from the camera. |
| 2026-08-06 | **Test scope: simulated two-process e2e (unattended) + a gated single-camera smoke test** | Only one machine is available here, so the real two-Mac run cannot be automated. The simulated harness runs both roles as real processes over a real socket with injected clock offset, skew, jitter and drops. The camera smoke test exercises the AVFoundation shim but triggers a TCC permission prompt, so it is a separate, explicitly-invoked target. |
| 2026-08-06 | Timestamps use `mach_absolute_time()` on macOS rather than `clock_gettime(CLOCK_MONOTONIC)` | That is the exact domain AVFoundation stamps `CMSampleBuffer`s in. Sharing the domain means a capture timestamp and a local clock reading are directly comparable with no conversion that could silently drift. |
| 2026-08-06 | Exposure estimate = `CMSampleBuffer` PTS + ½ exposure duration − per-machine calibration bias | PTS is a sensor-side capture time, not a delivery time, so it is already the right starting point; the half-exposure term moves it to the midpoint of integration; the bias term is the hook for calibrating residual per-device latency against an external strobe. |
| 2026-08-06 | Pairing is **optimal, not greedy**: non-crossing DP over the two sorted timelines | With cost `\|Δt\|` on two sorted sequences, an optimal matching is provably non-crossing, so an O(n·m) DP finds the true optimum. Maximizes pair count within `eps`, tie-broken on total absolute error. Greedy nearest-neighbour is easy to beat and would understate the achievable count. |
| 2026-08-06 | **Pairs accumulate in a fixed-capacity run-level reservoir across all trials**, rather than one trial being chosen as the winner | Measurement forced this. The two cameras do not reliably share a frame rate, and when rates differ the relative phase sweeps the whole period, so each trial contributes a *different* burst of tight pairs. Keeping one trial of five discarded four crossings — about a fivefold loss. Fixed capacity with worst-pair displacement keeps disk bounded however long the run lasts, and quality monotonically improves. |
| 2026-08-06 | **The caller asks for a number of pairs and a time budget**, not just a trial count | How many trials it takes to collect N good pairs depends on the rate drift between the two cameras, which is not knowable in advance. `trials`, `target_tight_pairs` and `time_budget_ns` are independent stopping conditions, whichever fires first; a run configured with none of them is refused rather than silently given a default, so a caller cannot believe they asked for something they did not. |
| 2026-08-06 | Repeated trials nudge MB's session start by the measured residual phase `−φ` | Free-running sensors cannot be phase-commanded directly; restarting a capture session re-seeds the phase. So this is a guided search, not a servo. Best trial is kept; the caveat is documented rather than hidden. |

## Open questions

- Is a learning document (`.tex` → `aligned.pdf`) in scope, per the standing
  project protocol in `Projects/CLAUDE.md`? Not started; the protocol's
  document rules (A*, B*) are not yet applicable. Likewise the static-site
  rule (W1). `README.md` and `docs/two-macs.md` currently carry the narrative.
- ~~No git remote configured, so nothing is pushed.~~ Resolved 2026-08-22:
  `origin` now points at github.com/sanya-shopper/3d-aligned and `main` is
  pushed there.
- **Why does this camera flip between exactly 29.98 and 23.12 fps?** Not
  explained. Lighting was ruled out as the sole cause; Reactions is enabled and
  untested as a factor. Less urgent now that the aggregate makes a rate
  mismatch survivable rather than fatal.
- The real two-Mac run has never been executed — only one machine is
  available here. The camera shim is verified against real hardware on one
  side; the two-host path is verified in simulation. See "What is *not*
  verified" below.

## Design

### Architecture

```
   MA (conductor)                             MB (follower)
   ┌───────────────────────────┐              ┌──────────────────────────┐
   │ BA                        │              │ BB                       │
   │  ┌─────────────────────┐  │   TCP over   │  ┌────────────────────┐  │
   │  │ conductor session   │◄─┼──TB/USB4 ────┼─►│ follower session   │  │
   │  └─────────┬───────────┘  │    bridge    │  └─────────┬──────────┘  │
   │            │              │              │            │             │
   │  ┌─────────▼───────────┐  │              │  ┌─────────▼──────────┐  │
   │  │ clock model         │  │              │  │ frame source (AVF) │  │
   │  │ matcher             │  │              │  └────────────────────┘  │
   │  │ frame store (slabs) │  │              └──────────────────────────┘
   │  └─────────┬───────────┘  │
   │            │              │
   │  ┌─────────▼───────────┐  │
   │  │ frame source (AVF)  │  │
   │  └─────────────────────┘  │
   └───────────────────────────┘
                │
                ▼
       run dir on MA's disk  ──►  aligned_reader API for downstream apps
```

### Threading

Deliberately minimal, because concurrency is where timing code goes to die.

- **MB has no threads.** Clock probing happens strictly *between* trials, so
  the capture loop is a straight line: pull a frame, send it, repeat. No
  interleaved control traffic, no socket write contention, no mutex.
- **MA has exactly one worker thread**, pulling local frames into the local
  store, while the main thread reads MB's frames off the wire. Both feed
  separate stores, so they do not contend.

### Disk

"Allocate space for ~500 frames from each mac" is taken literally. Each side
gets a **preallocated slab file** of `capacity × slot_bytes`, sized up front
after a free-space check (`ftruncate` + `F_PREALLOCATE` on macOS). NV12 frames
are fixed size, so a frame is just a slot index — random access is one `pread`,
and culling an MB frame is a slot returned to a free list rather than a
rewrite. Manifests (`frames_ma.csv`, `frames_mb.csv`, `pairs.csv`) map slots to
metadata.

### Clock agreement

NTP-style four-timestamp probes (`t1..t4`), min-RTT filtering to reject
asymmetric queueing delay, then a weighted least-squares regression of offset
against time to recover skew. Skew is only estimated when the retained samples
span enough wall time for the slope to mean anything; otherwise the model is a
pure offset. Probes run before *and* after each trial, so the fit brackets the
capture window.

### Culling

During a trial MA periodically walks the MB store and frees any slot whose
nearest local frame is farther than `cull_ns`, once MA's own timeline has
advanced safely past it. Bounds disk use and keeps the matcher's input small.

## Build plan

Order of work, each step committed as it goes green:

1. **Headers** — public API surface: status/time/clock, frame, transport,
   source, match, store, session.
2. **Core** — `clock.c`, `frame.c`, `match.c` (the DP), `store.c` (slab +
   frame store + run writer + reader).
3. **Wire** — `proto.c` (length-prefixed TLV framing, big-endian),
   `transport.c` (vtable + TCP + socketpair).
4. **Sessions** — `session.c` holding both the conductor and the follower
   state machines, plus the trial/retry loop and phase nudging.
5. **Synthetic source** — deterministic PRNG, configurable fps, jitter, drop
   rate and phase; embeds its own timestamp in the pixel data so tests can
   assert that content and metadata agree.
6. **AVFoundation shim** — `platform/source_avf.m`, built into the binaries.
7. **Apps** — `apps/ba.c`, `apps/bb.c`.
8. **Tests** — unit tests for the matcher, clock fit, protocol, slab/store and
   reader; a two-process e2e over real TCP; a shell-level test that drives the
   built binaries; the gated camera smoke test.
9. **Docs** — `README.md` and a two-Mac operating procedure.

### Toolchain

Plain `make`, no external dependencies. `-std=c99 -Wall -Wextra -Werror` with
`_POSIX_C_SOURCE=200809L`. Tests are a tiny assert harness, not a framework.
`make test` must be fully unattended; `make test-camera` is the one that
prompts.

## Session log

### 2026-08-06 — Session 1: repo bring-up

**Asked:** Start a fresh git repo and take notes on the chat in a repo file to
keep track of context.

**Done:**
- `git init` in `/Users/thv/Claude/Projects/aligned` (was an empty directory).
- Created this `NOTES.md` with conventions, decisions, open questions, and a
  session log.
- Added a `.gitignore` covering common macOS / editor / build cruft.

**Notes:**
- No tests exist yet, so the "check for green before commit" rule is not yet
  applicable; it should be honored as soon as there is anything to test.

### 2026-08-06 — Session 2: two-Mac frame alignment library

**Asked:** Build a small reusable portable C99 library that aligns camera
frames captured on two USB-connected MacBooks, embedded in two binaries
(`BA` conductor, `BB` follower), with repeated trials to maximize the count of
near-simultaneous frame pairs and a reader API for downstream apps. Asked
whether there was enough context to build and test e2e relatively unattended,
and to raise any ambiguity before starting.

**Clarified before starting** (four questions asked and answered; see the
Decisions table for the reasoning behind each):

1. Transport → TCP over the TB/USB4 bridge, behind a vtable.
2. Capture → C99 core + Objective-C AVFoundation shim in the binaries.
3. Payload → raw NV12 640×480.
4. Test scope → simulated two-process e2e, plus a gated camera smoke test.

Two constraints were surfaced and accepted rather than designed around: raw
peer-to-peer USB between two Macs is not possible on an ordinary cable, and
only one machine is available here, so the real two-laptop run stays a
documented manual step.

**Done:** all nine build steps. `make test` is green from a clean build:
`test_match`, `test_clock`, `test_proto`, `test_source`, `test_store`,
`test_e2e`, and `apps_e2e.sh`. `make test-camera` passes on this machine's
FaceTime HD camera.

**Two corrections to the plan, both discovered while building:**

1. **No exposure-duration term.** The design said `capture_ts` would be
   PTS + ½ exposure. `AVCaptureDevice.exposureDuration` turns out to be
   iOS-only — macOS has no public API for it, and the frame duration that *is*
   available is the sensor's cadence, not the shutter time. The PTS is
   therefore used unadjusted. This matters less than it sounds: the omitted
   term is near-identical on two machines running the same exposure, so it
   largely cancels in the MA−MB difference. The per-device residual does not
   cancel, and that is what `--bias-us` absorbs. Documented at the call site
   in `platform/source_avf.m` and in the README's calibration section.

2. **Camera geometry needed a different mechanism.** `AVCaptureSessionPreset-`
   `InputPriority` is also iOS-only. On macOS, attaching an input to a session
   reconfigures the device to match the session preset, silently discarding an
   `activeFormat` set beforehand. The shim asked for 640×480, received
   1280×720, and dropped every frame on an internal size check — presenting
   exactly like a dead camera. Fixed by driving geometry through a matching
   session preset plus explicit `kCVPixelBufferWidth/HeightKey` in
   `videoSettings`, and by making a geometry mismatch a reported error rather
   than a silent discard.

**Two bugs found by re-reading control paths, not by tests** (tests added
for the first):

- `fd_wait` returned `TIMEOUT` without polling when the budget was already
  spent, so `timeout_ms == 0` meant "never ready". The follower's STOP peek
  between frames could therefore never fire.
- The follower consumed a mid-trial `BYE` and then sent `TRIAL_END` to a
  conductor that had stopped listening, blocking until the socket dropped.

**Verified at full scale** (synthetic cameras, real defaults: 500 frames per
side, 640×480 NV12, 30 fps, two trials, injected 123.456 s clock offset,
18 ppm skew, 11 ms sensor phase):

- Clock model recovered the offset to within 9.5 µs and the skew as
  17.955 ppm against 18 ppm injected.
- Trial 0: 500 pairs, none within the 2 ms bar, mean |Δ| 10.83 ms — i.e. it
  measured the injected phase.
- Trial 1, armed with that phase subtracted: 500 pairs, **all 500** within
  2 ms, mean |Δ| 76 µs, max 171 µs.
- Slabs were exactly 500 × 460 800 bytes per side; the losing trial was
  deleted as designed; `aligned-dump` read all 500 pairs back with zero
  in-frame stamp mismatches.

**Real-camera numbers** (this machine, `make test-camera`): 60/60 frames,
33.355 ms mean interval against 33.333 nominal, and **30.9 ms mean delivery
latency**. That last number is the justification for the whole project — it is
how far a frame's arrival is from its capture, against a 33 ms frame period.

### 2026-08-06 — Hardware finding: the cable is USB NCM, not Thunderbolt

The second Mac was wired up and the link inspected. **A claim I made at design
time was wrong**, and it is worth recording precisely because the conclusion
drawn from it happened to be right anyway.

**What I said:** two MacBooks on an ordinary USB-C cable are both USB *hosts*,
neither can enumerate the other, so there is no raw bulk-transfer path and the
only option is the Thunderbolt/USB4 bridge.

**What is actually true:** Apple Silicon Macs can put a USB-C port into
*device* mode. A cable that carries USB without negotiating Thunderbolt still
produces a working point-to-point link, as USB CDC-NCM. So "neither can
enumerate the other" is false — one of them does act as a device.

**Measured on this pair:**

| Property | Value |
|----------|-------|
| Thunderbolt/USB4 | both buses report `No device connected` |
| `bridge0` | exists (members `en1`, `en2`), status **inactive**, no address |
| Active interface | `en8`, self-assigned `169.254.188.172`, MTU 1500 |
| Drivers | `AppleUSBNCMControl`, `AppleUSBNCMData`, `AppleUSBCDCCompositeDevice` |
| Peer | `brc0s-macbook-air.local` at `169.254.150.24` |
| RTT, 64 B | min **0.851 ms**, mean 1.272 ms, max 1.532 ms, 0 % loss over 50 |
| RTT, 1400 B | min 0.975 ms, mean 1.340 ms — barely worse, so bandwidth is not tight at this size |
| Peer open TCP ports | none of 22/445/548/631/3283/5900/7000 |

**Consequences:**

1. The transport decision stands, and is now *confirmed* rather than merely
   reasoned: the link is a network interface, TCP works over it directly.
2. **A real bug was exposed.** `app_print_interfaces()` only flagged
   `bridge*`, so it would have pointed the operator away from `en8` — the one
   interface that works here. Now fixed to flag self-assigned addresses.
3. The min RTT of 0.851 ms is the practical bound on clock agreement over this
   link. Because a round-trip probe cannot observe one-way asymmetry, the
   offset error can reach half the imbalance. Against a 33 ms frame period and
   a 2 ms tight threshold this is comfortable, but it is roughly 16x worse than
   the 53 µs loopback figure the synthetic full-scale run enjoyed, so expect
   real-hardware deltas well above that run's 76 µs mean.
4. No SSH on the peer, so the other Mac cannot be driven from here; the real
   two-Mac run still needs someone to start `BB` on it by hand.

**Still unmeasured:** throughput. 640x480 NV12 at 30 fps needs 13.8 MB/s
(110 Mbps). Large-packet RTT suggests headroom but does not prove the
sustained rate; measuring it needs a listener on the far side.

### 2026-08-06 — First real two-Mac run: rate mismatch, not phase

The run completed (386 pairs) but only 47 were within 2 ms, and every trial
was identical — the retry loop achieved nothing. Diagnosis, in order:

- Deltas ramp **linearly** across each trial (+3873 to −11738 µs over 16 s) and
  the histogram over one frame period is flat. That is a *rate* difference, not
  a phase offset.
- Measured in each machine's own clock: **MA 23.12 fps, MB 29.99 fps**. Every
  one of MA's 386 gaps was 43.2–43.3 ms — none at 33.3 or 66.7 — so this was a
  genuinely slower sensor, not dropped frames.

Three causes, nested:

1. **My bug.** `CMTimeMake((int64_t)(1e6/30.0), 1000000)` truncates to
   `33333/1000000` = 30.0003 fps, fractionally above the camera's reported
   30.000 maximum. AVFoundation threw; a bare `@try/@catch` swallowed it; the
   rate was never pinned. Fixed: durations now come from the
   `AVFrameRateRange`'s own exact `CMTime` at the endpoints, and a refused pin
   is reported.

2. **A macOS limitation that the fix does not remove.** Verified by probe on
   this FaceTime HD camera (macOS 26.5.2): `activeVideoMinFrameDuration` (the
   rate *ceiling*) is enforced; `activeVideoMaxFrameDuration` (the *floor*) is
   accepted and ignored; and the minimum cannot be raised at all — requesting
   20 fps reads back as `min=33.3333, max=50.0`. So the delivered rate is set
   by auto-exposure, not by the caller.

   **The cause of the drop is still unexplained.** I first attributed it to
   auto-exposure in dim light and stated that too confidently. Later
   measurements contradict it: 149 lux gave 29.68 fps, 184 lux gave 29.53, and
   **194 lux gave 23.12** — more light, lower rate — with
   `AELimitsReached = 0` throughout. Auto-exposure was not out of range.

   What is solid: the rate only ever takes two exact values on this machine,
   33.355 ms (29.98 fps) and 43.256 ms (23.12 fps), and flips between them
   across process launches. Two discrete states look like a mode switch, not
   continuous exposure adaptation. `reactionEffectsEnabled = 1` on this Mac
   (Center Stage, Portrait, Studio Light and Background Replacement all off);
   Reactions runs gesture detection on the stream and is a candidate, untested.

   A white fullscreen window does measurably raise the light the camera sees
   (+23% to +51% lux, reproducible) but was never shown to raise the frame
   rate, because the camera was already at its 30 fps ceiling whenever the
   lamp was tried. `apps/light.m` builds `aligned-light` for this; it is
   optional and unproven, and glare makes it unusable in some scenes.

3. **The smoke test hid it.** Its rate check allowed a 2x deviation, so it
   reported "passed" at 23 fps — the single most misleading thing in the
   project, and precisely the check that existed to catch this. Tightened to
   10%, and it now prints lux / AE-average / AE-target so the operator can
   watch the cause rather than infer it.

**Consequences for the design.** The retry loop assumes the two sensors run at
the same rate and differ only in phase. When rates differ, relative phase
sweeps the whole frame period and no nudge can help — so the conductor now
measures each camera's achieved rate every trial, prints it, and warns
explicitly when they disagree by more than 1%.

**A sweep is not purely bad news, and the current design wastes it.** With
mismatched rates the phase sweeps *through* perfect alignment once per beat
period, so each trial contains a burst of very tight pairs around the
crossing. The arithmetic checks out exactly: the ±2 ms window is 4/33.3 = 12%
of a period, and the run produced 47 tight pairs out of 386 = 12.2%. But
`keep_all_trials = 0` discarded four of the five crossings — the conductor
kept only the single best trial. **Aggregating across trials would have
yielded roughly 5x as many**, and that is precisely what the brief asked to
maximise. **Built the same day** — see the aggregation entry in the Decisions
table.

The clock machinery was never implicated: 273 µs best round trip, 20 µs fit
residual, 386 of 387 MA frames paired.

### What is *not* verified

Updated after the first real two-Mac run, which did happen.

- **A hardware run that produced a good result.** The run completed and the
  whole path worked — link, handshake, clock agreement, capture on both sides,
  streaming, storage, pairing, read-back — but it produced only 47 pairs
  within 2 ms because MA's camera ran at 23.12 fps against MB's 29.99. No run
  has yet been done with the two cameras at a matching rate, and none has been
  done since cross-trial aggregation was added. **The next run is the one that
  tests the thing this project is for.**
- **Why the camera changes rate.** It flips between exactly 29.98 and
  23.12 fps across process launches. Lighting was ruled out as the sole cause
  (194 lux gave 23 fps; 149 lux gave 29.7). Reactions is enabled on this
  machine and is an untested candidate. Now survivable rather than fatal,
  since the aggregate collects across the sweep.
- **Whether restarting a capture session re-seeds sensor phase.** The
  assumption behind phase nudging. Untestable so far because the rate mismatch
  swamps it: the phase was moving on its own. Only measurable once both
  cameras hold the same rate.
- **The calibration bias value.** The mechanism works and is tested; no strobe
  measurement has been made, so the correct per-machine constant is unknown
  and defaults to zero.
- **Sustained throughput over the cable.** RTT was measured (0.851 ms min) but
  not bandwidth; 640x480 NV12 at 30 fps needs 13.8 MB/s. The real run streamed
  500 frames per trial without complaint, which is suggestive but was never
  measured directly.
- **Aggregation on real hardware.** Verified end to end with synthetic
  cameras (150 pairs within 500 us collected across four trials, reservoir
  displacing worse pairs, stopping on target). Never yet exercised against two
  real cameras.

## Where to pick up

1. Get both cameras onto the same frame rate — try turning off Reactions and
   the other video effects in Control Center on both machines, then
   `camera_smoke` on each and compare the achieved rate. This is the one thing
   blocking a good result.
2. Re-run with a target rather than a trial count:
   `$BUILD/ba --want 400 --time-budget-sec 300`. Expect roughly 7-8 trials if
   the ~12% tight yield persists, fewer if the rates now agree.
3. `$BUILD/dist/` on MB is stale — `bb` and `camera_smoke` both changed. Re-copy
   before the next run.

(Distilled for solo re-entry — exact commands, expected outcomes, and
traps — in `RETURN.md`, 2026-08-21.)
