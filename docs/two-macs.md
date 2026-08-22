# Running a real two-Mac capture

This is the operating procedure for the hardware run. Everything here has to
be done by hand at least once; the automated tests cover the software, not the
cable.

Throughout, **MA** is the machine that conducts (runs `BA`) and **MB** is the
one that follows (runs `BB`).

## 1. Bring up the link

Connect the two Macs with a USB-C cable. It must be a cable that carries data —
many charge-only cables look identical and will leave you debugging software
that is working fine.

The link will come up as **one of two things**, and you need to know which,
because they are different interfaces:

| Link | Interface | When you get it |
|------|-----------|-----------------|
| Thunderbolt/USB4 bridge | `bridge0` | The cable and both machines negotiate Thunderbolt |
| USB CDC-NCM peer link | an ordinary `enN` | The cable carries USB but not Thunderbolt |

The second case surprises people. Apple Silicon Macs can put a USB-C port into
*device* mode, so even a cable that never negotiates Thunderbolt gives you a
working point-to-point network link, driven by `AppleUSBNCMControl` and
`AppleUSBNCMData`. Nothing in the interface name says "this is the cable".

> **Why not raw USB?** Either way the link surfaces as a network interface, so
> sockets are the natural API. Underneath, the device-mode endpoints belong to
> Apple's NCM driver; a raw bulk-transfer backend would have to displace it.
> `aligned_transport` is the seam where such a backend would attach if it were
> ever worth doing.

### Finding the right interface

Check Thunderbolt first:

```sh
ifconfig bridge0                       # UP with an address?
system_profiler SPThunderboltDataType  # "No device connected" means no TB link
```

If Thunderbolt reports no device, look for the NCM interface instead. The
reliable signature is a **self-assigned `169.254.x.y` address** on an
interface that is not your Wi-Fi:

```sh
ifconfig | grep -B4 '169\.254\.'
```

To confirm it is really the cable and find the other Mac in one step, ask the
link who is on it:

```sh
ping6 -c 3 -I <iface> ff02::1     # all-nodes multicast; the peer answers
arp -a -i <iface>                 # now shows the peer's name and IPv4
```

A healthy direct link looks like this — note the sub-millisecond round trip
and the peer's hostname appearing in the ARP table:

```
16 bytes from fe80::1008:3ed8:b392:26a8%en8, icmp_seq=0 hlim=64 time=0.789 ms
brc0s-macbook-air.local (169.254.150.24) at a2:e0:50:6:2b:dc on en8 [ethernet]
```

`BA` also prints the candidates itself at startup and flags anything holding a
self-assigned address.

If Thunderbolt Bridge exists but has no address: System Settings → Network →
**Thunderbolt Bridge** → set "Configure IPv4" to **Using DHCP** and let it fall
back to a `169.254.x.y` self-assigned address. That is normal and works fine.

Confirm the two can see each other before involving `aligned` at all:

```sh
# on MB, using MA's address on the cable interface
ping -c 20 169.254.x.y
```

If ping fails, stop here. Nothing downstream will work and the failure will be
much harder to read once two cameras are involved.

Note the **minimum** round trip it reports. That number bounds how well the two
clocks can be related: a round-trip probe cannot see one-way asymmetry, so the
clock offset error can be as much as half the imbalance. On a measured NCM link
between two MacBook Airs the minimum was 0.851 ms, which is comfortable against
a 33 ms frame period but is not nothing — it is why `--tight-us` defaults to
2000 rather than something heroic.

## 2. Get BB onto MB

Only **MB** needs anything copied to it, and only three files. MA keeps every
frame, so the follower is all the far side runs.

Build them first, on MA:

```sh
make dist
BUILD=~/Claude/Projects/_buildoutput/3d-aligned   # where the Makefile puts binaries
```

That produces, in `$BUILD/dist/`:

| File | Size | What it is |
|------|------|------------|
| `bb` | ~269 KB | the follower |
| `camera_smoke` | ~268 KB | verifies MB's camera before you commit to a run |
| `aligned-light` | ~136 KB | the screen-as-lamp: keeps the scene bright enough that the camera holds its rate |

Those three files are the entire contents of `$BUILD/dist/` — nothing else in
there to sort through when you open it in Finder.

All three are **universal** (`arm64` + `x86_64`) and statically contain the whole
library — they link nothing but system frameworks, so there is no runtime, no
dylib and no source tree to copy alongside them. Confirm with:

```sh
lipo -archs $BUILD/dist/bb          # arm64 x86_64
otool -L $BUILD/dist/bb             # only /usr/lib and /System/Library
```

You do **not** need `ba`, `aligned-dump`, the Makefile, or the source on MB.

### Copying by AirDrop

1. In Finder, open `$BUILD/dist/`, select all three files,
   right-click → **Share** → **AirDrop**, and pick MB.
2. Accept on MB. They land in `~/Downloads`.

Then, on MB, in Terminal:

```sh
cd ~/Downloads

# AirDrop tags every received file as quarantined.  Gatekeeper will refuse to
# run an unsigned command-line binary that carries that tag -- you get
# "cannot be opened because the developer cannot be verified", and there is no
# Open Anyway button for a CLI tool.  Strip it, and restore the executable
# bit, which AirDrop does not reliably preserve:
xattr -c bb camera_smoke aligned-light && chmod +x bb camera_smoke aligned-light

./bb --help          # should print usage
```

`xattr -c` clears every extended attribute and succeeds quietly when there is
nothing to clear, which is why it is preferable here to
`xattr -d com.apple.quarantine` — that form fails with "No such xattr" when
the tag is absent and breaks the `&&` chain.

If something still refuses to run, these three isolate which step failed:

```sh
xattr -l bb      # silent means the quarantine tag is gone
ls -l bb         # want -rwxr-xr-x
file bb          # want "Mach-O universal binary"
```

> These binaries are ad-hoc signed by the linker, not notarised by Apple. That
> is why the quarantine tag has to come off by hand. Do this only for binaries
> you built yourself and moved deliberately, which is exactly this case.

### Copying by ssh instead (better, if you are willing to enable it)

Right now MB is not listening on port 22 — I checked, it is closed. But
**ssh works fine over this cable** once Remote Login is on, and it is worth
enabling: it turns a walk-across-the-room into a one-line command, which
matters because you will want to re-run trials.

On **MB**: System Settings → General → **Sharing** → turn on **Remote Login**.

Then from MA, using MB's address on the cable interface:

```sh
scp $BUILD/dist/bb $BUILD/dist/camera_smoke $BUILD/dist/aligned-light  you@169.254.150.24:~/
ssh you@169.254.150.24 'chmod +x ~/bb ~/camera_smoke ~/aligned-light'
```

Files copied by `scp` are **not** quarantined, so the `xattr` step is
unnecessary on this route.

With ssh available you can then drive the whole run from MA — see
[step 4](#4-run-it).

#### One catch: cameras and ssh

macOS gates camera access through TCC, its privacy database, and TCC decides
what to allow based on which application is *responsible* for the process. A
binary you launch from Terminal is Terminal's responsibility, and Terminal can
be prompted. A binary launched over ssh is a child of `sshd`, which has no
window to put a prompt in — so the request may be **denied outright rather
than prompted**, and `bb` will report `camera: unsupported`.

Do not find this out in the middle of a run. Test it in five seconds, from MA:

```sh
ssh you@169.254.150.24 '~/camera_smoke'
```

- **If it captures 60 frames**, ssh-driven runs work on your setup and you are
  done — use the one-command form in [step 4](#4-run-it).
- **If it reports `could not open the camera: unsupported`**, TCC refused.
  Grant it explicitly on MB: System Settings → Privacy & Security → **Camera**,
  then add `bb` and `camera_smoke` (drag them in from Finder, ⇧⌘G to type the
  path). Re-run the test.
- **If that still fails**, ssh can still do all the file copying and every
  non-camera command; just start `bb` itself from a Terminal window on MB. You
  only have to do that once per run, not once per trial.

The binaries carry an ad-hoc signature with a fixed identifier
(`org.aligned.bb`), which gives TCC something stable to attach a grant to. It
is not a notarised signature and buys no trust — but without a fixed
identifier a grant would be even more likely to evaporate when you copy over a
rebuilt binary. Expect to re-approve after a rebuild regardless; that is what
an unsigned tool costs.

## 3. Grant camera access on both machines

Both binaries open the built-in camera. The first run triggers a macOS
permission prompt attributed to whichever terminal application launched them,
so it has to happen once, interactively, on each machine.

On **MA**, from the source tree:

```sh
make test-camera
```

On **MB**, using the binary you just copied:

```sh
~/camera_smoke          # or ~/Downloads/camera_smoke if you used AirDrop
```

> Do this on MB *before* the real run, **at MB's own keyboard**. If the first
> thing that ever opens MB's camera is `bb` launched over ssh, there is no
> session for the prompt to appear in and the request is refused rather than
> asked. See [cameras and ssh](#one-catch-cameras-and-ssh) above.

Either way it captures 60 frames and reports the frame interval and the
delivery latency. A healthy result looks like:

```
captured 60 of 60 frames
frame interval: mean 33.355 ms (min 33.350, max 33.360); nominal 33.333
delivery latency (arrival - capture): mean 30.859 ms (min 30.064, max 32.797)
```

That ~31 ms delivery latency is the whole reason this project exists: it is
how far a frame's *arrival* is from the instant it was actually captured.
Pairing on arrival times would be wrong by roughly a whole frame period.

If it reports `0 of 60 frames` with a geometry complaint, the camera does not
support the requested size — pick another with `--width`/`--height`.

## 4. Run it

Start **BA first**. It listens and waits.

```sh
# On MA -- ask for a number of pairs and a time limit, not a trial count
$BUILD/ba --want 400 --time-budget-sec 300 --root ~/aligned-runs
```

`--want N` runs trials until the run has collected N pairs within `--tight-us`
of each other, and `--time-budget-sec` stops it regardless. This is usually
what you want: how many trials it takes depends on how far apart the two
cameras' frame rates drift, which is not knowable up front. `--trials N` still
works as a hard ceiling, and `--keep N` bounds how many pairs (and therefore
how much disk) the run retains.

BA prints its port and enumerates the local addresses, flagging the one that
looks like the cable:

```
BA listening on port 47800
local addresses (BB should dial the one on the cable):
  en0        172.20.10.2
  en8        169.254.188.172                     <-- self-assigned: likely the direct cable
waiting up to 600s for BB...
```

Then on MB, dial **MA's** address from that list — `169.254.188.172` in this
example, not MB's own:

```sh
# On MB
~/bb --host 169.254.188.172
```

BB retries the connection for two minutes by default, so it does not matter
much which one you start first — but BA first is the intended order.

### Driving both ends from MA, if you enabled ssh

Once Remote Login is on, the whole run is one command. Start BB in the
background over ssh, then BA in the foreground:

```sh
# From MA.  MB_ADDR is MB's address; MA_ADDR is MA's own, which BB dials back.
MB_ADDR=169.254.150.24
MA_ADDR=169.254.188.172

ssh you@$MB_ADDR "~/bb --host $MA_ADDR --quiet" &
$BUILD/ba --frames 500 --trials 5 --root ~/aligned-runs
wait
```

`-n` is worth adding to the ssh invocation (`ssh -n ...`) if you find it
swallowing your terminal input.

This is the form worth using once you are iterating on trial counts or frame
rates, because a five-trial run at 500 frames takes well over a minute and you
will want to change one parameter and go again.

## 5. Read the result

BA finishes with:

```
matched pairs directory : /Users/you/aligned-runs/run-1785992796-57464/pairs
matched pairs           : 487
  within 2000 us        : 412
mean |delta|            : 743.2 us
max  |delta|            : 15980.1 us
collected over          : 5 trial(s) in 96.8 s
stopped because         : trial limit reached
run directory           : /Users/you/aligned-runs/run-1785992796-57464
```

`run.txt` in the run directory has the per-trial breakdown, including how the
phase nudge moved between trials and what the clock model settled on. The
`best round trip` line there is worth reading: it bounds how precisely the two
clocks can possibly be related, so it is the floor under every `delta` in the
run.

Walk the pairs with:

```sh
$BUILD/aligned-dump --list <pairs-directory>
$BUILD/aligned-dump --extract 0 --out /tmp <pairs-directory>   # two PGM files
```

## 6. Calibrate (optional, but do it before trusting the numbers)

The timestamps are the best estimate the software can make, but there is a
residual the software cannot see. macOS gives no public API for the exposure
duration, so the timestamp is not moved to the midpoint of integration; and
each camera has its own pipeline delay.

The shared part largely cancels in the MA−MB difference. The per-device part
does not.

To measure it:

1. Point both cameras at the same fast, sharp light transition — a strobe, or
   a screen alternating black and white at a known rate.
2. Run a short trial.
3. Open `pairs.csv` and look at the `delta_ns` column. A *systematic* offset —
   the mean, not the spread — is the difference in pipeline delay between the
   two machines.
4. Feed half of it to each side, or all of it to one:

```sh
# On the machine whose frames are systematically late
$BUILD/bb --host ... --bias-us 4200
```

`--bias-us` is subtracted from every capture timestamp on that machine, so a
positive bias moves its frames earlier.

Re-run and confirm the mean `delta_ns` is now near zero. The spread will not
change; that is jitter, not bias.

## Troubleshooting

**BB says "connect: timed out".** The link is not up, or you dialled the wrong
address. Two easy mistakes: pointing BB at MB's own address instead of MA's,
and using the Wi-Fi address instead of the cable one. `ping` MA from MB first.

**MB says "cannot be opened because the developer cannot be verified".** The
AirDropped binary still carries its quarantine tag. On MB:
`xattr -d com.apple.quarantine ~/Downloads/bb`.

**MB says "Permission denied" or "command not found" running `./bb`.** The
executable bit did not survive the copy: `chmod +x ~/Downloads/bb`.

**MB says "bad CPU type in executable".** The binary is not universal — that
happens if you copied `$BUILD/bb` rather than `$BUILD/dist/bb`. Run `make dist`
and copy from there; check with `lipo -archs`.

**BB over ssh says `camera: unsupported`, but works fine from MB's own
Terminal.** TCC refused the camera to an ssh-launched process. See
[cameras and ssh](#one-catch-cameras-and-ssh).

**BA says "peer connected" then the run fails with "unsupported".** The two
cameras disagree on geometry. `aligned` refuses to rescale, because silently
reinterpreting one side's frames would make every downstream comparison wrong
in a way that only surfaces when someone looks at the pixels. Pass the same
`--width`/`--height`/`--format` to both.

**Very few pairs, or none.** Check `run.txt`:

- If `ma` and `mb` frame counts are both low, a camera is not keeping up —
  lower `--fps` or `--frames`.
- If both counts are high but `pairs` is low, the pair window is too tight for
  the clock agreement you achieved. Compare `best round trip` against
  `--eps-us`; if the round trip is comparable to the window, the link is the
  limit, not the cameras.
- If `culled` is very large, the two capture windows barely overlapped.
  Increase `--warmup-ms` so both sides are genuinely running before the start
  deadline.

**Pairs are plentiful but `within N us` stays at zero across all trials.** The
sensors are locked at an unlucky relative phase and the nudge is not shifting
it. This is the documented limitation of the approach: phase cannot be
commanded, only re-seeded by restarting the session, and some devices come back
to the same phase every time. More `--trials` is the only lever, and it may not
help.

**Disk fills up.** 500 NV12 frames at 640×480 is about 230 MB per side per
trial. Space is reserved up front, so the run fails immediately rather than
halfway. Drop `--keep-all` (the default already deletes losing trials), reduce
`--frames`, or point `--root` at a bigger volume.
