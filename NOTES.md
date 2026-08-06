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
| 2026-08-06 | Fresh git repo initialized in `/Users/thv/Claude/Projects/aligned` | Requested at session start; work should be versioned from the first commit. |
| 2026-08-06 | Chat context tracked in `NOTES.md` at repo root | Keeps session context durable and reviewable in git history rather than living only in a conversation. |
| 2026-08-06 | **Transport: TCP over the Thunderbolt/USB4 bridge interface**, behind a `aligned_transport` vtable, with a `socketpair` backend for tests | Two MacBooks on a plain USB-C cable are both USB *hosts*; neither can enumerate the other, so there is no raw bulk-transfer path. The same cable does carry the TB/USB4 bridge, which macOS exposes as a point-to-point network interface. Raw USB would require a host-to-host bridge cable with a bridge chip. The vtable keeps that door open. |
| 2026-08-06 | **Capture lives outside the core**: pure C99 library exposes a frame-source vtable; the AVFoundation backend is a thin Objective-C file compiled into `BA`/`BB` only | AVFoundation is Objective-C, so it cannot live inside a portable C99 core. Keeping it in the binaries preserves the library's portability claim and lets tests substitute a synthetic source. |
| 2026-08-06 | **Default payload: raw NV12 640x480** (460 800 B/frame; 500 frames ≈ 230 MB/side) | Chosen for byte-exact determinism and no codec dependency. The library itself stays format-agnostic — frames are opaque bytes plus metadata — so this is only what `BA`/`BB` request from the camera. |
| 2026-08-06 | **Test scope: simulated two-process e2e (unattended) + a gated single-camera smoke test** | Only one machine is available here, so the real two-Mac run cannot be automated. The simulated harness runs both roles as real processes over a real socket with injected clock offset, skew, jitter and drops. The camera smoke test exercises the AVFoundation shim but triggers a TCC permission prompt, so it is a separate, explicitly-invoked target. |
| 2026-08-06 | Timestamps use `mach_absolute_time()` on macOS rather than `clock_gettime(CLOCK_MONOTONIC)` | That is the exact domain AVFoundation stamps `CMSampleBuffer`s in. Sharing the domain means a capture timestamp and a local clock reading are directly comparable with no conversion that could silently drift. |
| 2026-08-06 | Exposure estimate = `CMSampleBuffer` PTS + ½ exposure duration − per-machine calibration bias | PTS is a sensor-side capture time, not a delivery time, so it is already the right starting point; the half-exposure term moves it to the midpoint of integration; the bias term is the hook for calibrating residual per-device latency against an external strobe. |
| 2026-08-06 | Pairing is **optimal, not greedy**: non-crossing DP over the two sorted timelines | With cost `\|Δt\|` on two sorted sequences, an optimal matching is provably non-crossing, so an O(n·m) DP finds the true optimum. Maximizes pair count within `eps`, tie-broken on total absolute error. Greedy nearest-neighbour is easy to beat and would understate the achievable count. |
| 2026-08-06 | Repeated trials nudge MB's session start by the measured residual phase `−φ` | Free-running sensors cannot be phase-commanded directly; restarting a capture session re-seeds the phase. So this is a guided search, not a servo. Best trial is kept; the caveat is documented rather than hidden. |

## Open questions

- Is a learning document (`.tex` → `aligned.pdf`) in scope, per the standing
  project protocol in `Projects/CLAUDE.md`? Not started; the protocol's
  document rules (A*, B*) are not yet applicable.
- No git remote configured, so nothing is pushed. Add one when there is a
  destination.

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

**In progress:** the build plan above, steps 1–9.
