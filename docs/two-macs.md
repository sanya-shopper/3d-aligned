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

## 2. Grant camera access

Both binaries open the built-in camera. The first run triggers a macOS
permission prompt attributed to whichever terminal application launched them.

Do this once on each machine, before the real run:

```sh
make test-camera
```

It captures 60 frames and reports the frame interval and the delivery latency.
A healthy result looks like:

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

## 3. Run it

Start **BA first**. It listens and waits.

```sh
# On MA
./build/ba --frames 500 --trials 5 --root ~/aligned-runs
```

BA prints its port and enumerates the local addresses, marking the bridge:

```
BA listening on port 47800
local addresses (BB should dial the bridge one):
  en0        192.168.1.24
  bridge0    169.254.83.11                     <-- Thunderbolt/USB4 bridge
waiting up to 600s for BB...
```

Then on MB, dial that bridge address:

```sh
# On MB
./build/bb --host 169.254.83.11
```

BB retries the connection for two minutes by default, so it does not matter
much which one you start first — but BA first is the intended order.

## 4. Read the result

BA finishes with:

```
matched pairs directory : /Users/you/aligned-runs/run-1785992796-57464/trial-003
matched pairs           : 487
  within 2000 us        : 412
mean |delta|            : 743.2 us
max  |delta|            : 15980.1 us
best of                 : 5 trial(s)
run directory           : /Users/you/aligned-runs/run-1785992796-57464
```

`run.txt` in the run directory has the per-trial breakdown, including how the
phase nudge moved between trials and what the clock model settled on. The
`best round trip` line there is worth reading: it bounds how precisely the two
clocks can possibly be related, so it is the floor under every `delta` in the
run.

Walk the pairs with:

```sh
./build/aligned-dump --list <pairs-directory>
./build/aligned-dump --extract 0 --out /tmp <pairs-directory>   # two PGM files
```

## 5. Calibrate (optional, but do it before trusting the numbers)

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
./build/bb --host ... --bias-us 4200
```

`--bias-us` is subtracted from every capture timestamp on that machine, so a
positive bias moves its frames earlier.

Re-run and confirm the mean `delta_ns` is now near zero. The spread will not
change; that is jitter, not bias.

## Troubleshooting

**BB says "connect: timed out".** The bridge is not up, or you used the wrong
address. Check `ping` first. Verify with `ifconfig bridge0` on both ends.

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
