# aligned

A small, portable C99 library for pairing camera frames captured on **two
different Macs** by the instant the photons hit each sensor — not by when
either program happened to receive the frame.

Two MacBooks are joined by a USB-C cable. `BA` runs on **MA** and conducts;
`BB` runs on **MB** and follows. Both grab frames from their built-in cameras,
MB streams its frames to MA, and MA stores both sides and pairs them up. The
experiment repeats, trying to increase the number of pairs that were captured
very nearly simultaneously. At the end, `BA` prints where the pairs are and how
many there were, and a small reader API lets another program walk them.

```
    MA (conductor)                              MB (follower)
    ┌──────────────────────────┐                ┌─────────────────────────┐
    │ BA                       │                │ BB                      │
    │   conductor session  ◄───┼── TCP over ────┼──►  follower session    │
    │   clock model            │   TB/USB4      │     frame source        │
    │   matcher                │    bridge      │                         │
    │   frame store (slabs)    │                └─────────────────────────┘
    │   frame source           │
    └───────────┬──────────────┘
                ▼
        run directory  ──►  aligned_reader API
```

## The hard part is not the plumbing

Getting bytes across the cable is easy. Deciding *when a frame happened* is
not, and that is what this library is about.

**A frame's arrival time is nearly meaningless.** Between the photons and your
`read()` there is sensor readout, an ISP, a USB or PCIe hop, a kernel driver,
AVFoundation's own queueing, and your process's scheduling. That chain adds
tens of milliseconds and it is not constant. At 30 fps a frame period is 33 ms,
so pairing on arrival time can easily be a whole frame wrong.

What we use instead is the `CMSampleBuffer` **presentation timestamp**, which
AVFoundation stamps on the host clock near the point of capture. The library's
`aligned_now()` is deliberately `mach_absolute_time()` scaled to nanoseconds —
the very same clock — so a capture timestamp and a local clock reading can be
subtracted directly, with no conversion in between to be subtly wrong about.

**The two machines' clocks are unrelated.** Each Mac's monotonic clock starts
at its own boot, so MB's timestamps are meaningless to MA until they are mapped
into MA's domain. The library measures that mapping with NTP-style four-
timestamp probes, keeps only the lowest-round-trip samples (the ones least
distorted by queueing delay), and regresses offset against time to recover
clock skew as well. Probes run before *and* after every capture window, so the
fit brackets the frames it is used on.

**What is left is honest error.** A round-trip probe cannot see one-way
asymmetry: if the reply path is consistently slower than the request path by
*d*, every offset estimate is wrong by *d/2*, and no amount of averaging fixes
it. That is why the fit prefers the fastest probes, and why the run report
prints the best round trip it saw — it is the bound on how well you can
possibly know the offset. `tests/test_clock.c` asserts this error rather than
pretending it is zero.

## What it does with the frames

**Pairing is optimal, not greedy.** Given MA's and MB's capture instants (both
in MA's domain, both sorted), the matcher maximises how many pairs fall within
`eps`, breaking ties by minimising total absolute error. Greedy
nearest-neighbour is easy to beat: it will happily consume a frame that a later,
tighter pair needed. Because the cost is `|ta − tb|` on two sorted sequences,
an optimal matching is provably non-crossing, so an O(n·m) dynamic program
finds the true optimum. `tests/test_match.c` checks it against brute-force
enumeration on hundreds of random inputs.

**Culling is bounded and safe.** During a trial, any MB frame older than MA's
newest frame by more than the cull window can never find a partner — every
future MA frame is later still. Those frames are dropped and their disk slots
returned to a free list. Frames newer than that horizon are left alone, because
their partner may not have arrived yet.

**Pairs accumulate across trials.** This is the part that measurement forced,
not design. The two cameras do not reliably run at the same frame rate —
macOS enforces a rate ceiling but not a floor, so one machine can settle at
23 fps while the other holds 30 — and when the rates differ the relative phase
does not sit still, it *sweeps* through the whole frame period. Each trial
therefore passes through perfect alignment once and yields a burst of very
closely matched pairs around that crossing.

So the run keeps a **reservoir of the best pairs across every trial** rather
than picking a winning trial. Capacity is fixed and reserved up front; once
full, a new pair is admitted only by displacing the worst one held. Disk stays
bounded however long the run goes on, and quality only improves. Measured on
the real hardware, keeping one trial out of five discarded four crossings —
roughly a fivefold loss.

**Ask for pairs, not trials.** How long it takes to collect N good pairs
depends on how far apart the two cameras drift, which you cannot know in
advance. So the conductor takes a target and a time budget:

```sh
BUILD=~/Claude/Projects/_buildoutput/3d-aligned   # where the Makefile puts binaries
$BUILD/ba --want 400 --time-budget-sec 300
```

It runs trials until the reservoir holds 400 pairs within `--tight-us`, the
budget expires, or `--trials` is hit — and the report says which.

**Phase nudging is still there** — after each trial the conductor measures the
residual phase (a circular mean over one frame period; a plain average would
be wrong at the wrap) and shifts the next trial's start by minus that. It
helps when the rates *do* match. When they do not, it cannot converge, and the
reservoir is what actually accumulates the result.

## Storage

Space for the frames is reserved before the cameras start, not grown as the run
proceeds — a run either has room for everything it promised or fails up front,
rather than dying with the experiment half captured.

Each side gets a preallocated **slab** of fixed-size slots. Because NV12 frames
are a fixed size, a frame is just a slot index: random access is one `pread`,
and culling is a slot handed back rather than a file rewrite.

```
<root>/run-<seconds>-<pid>/
    run.txt              summary, per-trial table, why the run stopped
    pairs/               <-- the result: best pairs across every trial
        ma.slab          preallocated: capacity x frame bytes
        mb.slab
        frames_ma.csv    slot -> metadata
        frames_mb.csv    (timestamps here are mapped into MA's domain)
        pairs.csv        with raw and mapped timestamps, and which trial
    trial-000/           per-trial working data; deleted as the run proceeds
```

`pairs/` is what BA reports and what you open with `aligned_reader`. Trial
directories are working space and are deleted once their pairs have been
offered to the reservoir; `--keep-all` retains them. Peak disk is the
reservoir (`--keep`, default: the larger of `--frames` and `--want`) plus one
trial.

## Building

No dependencies beyond a C99 compiler and a POSIX system.

```sh
make            # library, binaries, tests
make test       # the unattended suite
make test-camera  # opens the real camera; prompts for access
```

Everything is built into `~/Claude/Projects/_buildoutput/3d-aligned/`
(the `$BUILD` in the command examples), never into the repo tree.

`libaligned.a` is pure C99 + POSIX.1-2008. The Objective-C AVFoundation
backend lives in `platform/source_avf.m` and is compiled into the binaries
only, so the library itself stays portable.

## Running it on two Macs

See [`docs/two-macs.md`](docs/two-macs.md) for the full procedure, including
how to bring up the Thunderbolt/USB4 bridge and find the address BB should
dial.

The short version:

```sh
# On MA
$BUILD/ba --frames 500 --trials 5

# On MB, using the bridge address BA printed
$BUILD/bb --host 169.254.x.y
```

BA prints something like:

```
matched pairs directory : aligned-runs/run-1785992796-57464/pairs
matched pairs           : 487
  within 2000 us        : 412
mean |delta|            : 743.2 us
max  |delta|            : 15980.1 us
collected over          : 5 trial(s) in 96.8 s
stopped because         : trial limit reached
run directory           : aligned-runs/run-1785992796-57464
```

### A note on the cable

A USB-C cable between two Macs can come up as one of two different links, and
which one you get depends on the cable and the machines:

- **Thunderbolt/USB4 bridge.** macOS presents this as `bridge0`, aggregating
  the Thunderbolt port interfaces.
- **USB CDC-NCM peer link.** Apple Silicon Macs can put a USB-C port into
  device mode, so a cable that carries USB but does not negotiate Thunderbolt
  still produces a working point-to-point network link — driven by
  `AppleUSBNCMControl`/`AppleUSBNCMData`. It shows up as an ordinary `enN`
  interface with nothing in the name to tell you it is the cable.

Either way the link reaches userspace as a network interface, which is why
this library speaks TCP over it. Going underneath that to raw USB bulk
transfers would mean displacing Apple's NCM driver, which owns the device-mode
endpoints; `aligned_transport` is the seam where such a backend would attach.

Because the NCM case is not identifiable by interface name, `BA` flags any
interface holding a self-assigned `169.254.x.y` address as a likely direct
cable — that is the real signature of two machines wired together with no DHCP
between them.

Measured on one such NCM link between two MacBook Airs: **0.851 ms minimum
round trip**, 1.27 ms mean, no loss. That minimum is the figure that matters,
because it bounds how precisely the two clocks can be related — see
`run.txt`'s `best round trip` line.

## Using the pairs from your own program

```c
#include <aligned/store.h>

static int on_pair(const aligned_pair_info *info,
                   const void *a, const void *b,
                   size_t frame_bytes, void *user)
{
    /* a and b are NV12 frames captured info->delta_ns apart.
     * The buffers are valid for the duration of this call. */
    printf("pair %zu: %+.3f ms apart\n", info->index, info->delta_ns / 1e6);
    return 0;   /* non-zero stops the walk and is returned to the caller */
}

aligned_reader *r = NULL;
if (aligned_reader_open(pairs_dir, &r) == ALIGNED_OK) {
    aligned_reader_foreach(r, on_pair, NULL);
    aligned_reader_close(r);
}
```

`aligned_reader_info` and `aligned_reader_load` are there if you would rather
index into the pairs than iterate them. `apps/aligned_dump.c` is a complete
worked example.

## Calibration

`capture_ts` is the best estimate the software layer can make, but it is not
the truth. Two residuals are unaccounted for:

- macOS has no public API for the **exposure duration**, so the timestamp is
  not shifted to the midpoint of integration. This term is nearly identical on
  two machines running the same exposure, so it largely cancels in the MA−MB
  difference that pairing depends on.
- Per-device pipeline differences do **not** cancel.

`--bias-us` on each binary subtracts a per-machine constant from every capture
timestamp. Measure it once — point both cameras at a strobe or a flashing
screen, run a trial, and look at the systematic offset in `pairs.csv` — then
bake it in.

## Layout

| Path | What is in it |
|------|---------------|
| `include/aligned/` | the public API |
| `src/clock.c` | monotonic time, clock probe fitting, domain conversion |
| `src/match.c` | the optimal non-crossing matcher |
| `src/store.c` | slabs, culling, manifests, the reader |
| `src/proto.c` | wire encoding and framing |
| `src/transport.c` | the vtable, TCP, and a socketpair for tests |
| `src/source.c` | the source vtable and the synthetic camera |
| `src/session.c` | the conductor and follower state machines |
| `platform/source_avf.m` | AVFoundation capture (not in the library) |
| `apps/` | BA, BB, and `aligned-dump` |
| `tests/` | unit tests, two-process e2e, and the camera smoke test |

## Testing

`make test` is fully unattended and needs no camera:

- `test_match` — the matcher, including a brute-force cross-check
- `test_clock` — offset and skew recovery from synthetic probes, and the
  asymmetry error bound
- `test_proto` — exact wire layout, framing, and desynchronisation handling
- `test_source` — the synthetic camera's cadence, jitter, drops and stamps
- `test_store` — slabs, slot reuse, culling, and the write/read round trip
- `test_e2e` — two real processes over a real socket, with the child's entire
  clock domain shifted so it stands in for a second host honestly
- `apps_e2e.sh` — the actual binaries, end to end, verified with
  `aligned-dump`

`make test-camera` is separate because it prompts for camera access. It checks
the invariants the simulation cannot: that capture timestamps increase, that
they precede arrival times, and that the gap between them is a real pipeline
latency rather than zero.
