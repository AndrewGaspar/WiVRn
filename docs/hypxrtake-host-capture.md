# `.hypxrtake` — host-side capture

Phase 1 of `docs/openxr/research/27-full-fidelity-capture.md` in the HypXRland
tree: record each source at its origin, at its own best fidelity, stamped into
one timeline, and compose the video offline where the radio and the XR2's encode
budget are irrelevant.

This branch carries the **host** half only — the composited eye buffers, the
application audio, the stamped pose/fov track and the host↔device clock series.
It is entirely host side: nothing crosses the wire, the headset is never told a
take is running, and `protocol_version` is unchanged (`0x593b34ecc1a02b60`,
verified against the pristine branch). The passthrough cameras and the raw mic
are Phase 2 and live on the device.

The on-device `hypxrrecorder` (see `docs/hypxrrecorder-host-control.md` and the
capture-tuning worktree) is not superseded. It stays the *instant* tier: one
file, zero post, good enough for a bug report. This is the *filming* tier.

## The verbs

```sh
wivrnctl take start [--out DIR] [--overlay-hz N] [--encoder ffv1|png|utvideo]
wivrnctl take stop
wivrnctl take status
```

- `--out` defaults to `~/Videos`, the same default a `recorder pull` uses. The
  bundle is a directory inside it.
- `--overlay-hz` defaults to **45**. The compositor composites at the headset's
  refresh rate; the overlay tap decimates to this. Every composited frame is
  still recorded in `telemetry.jsonl` at full rate — poses are cheap and a pose
  that was never written down is gone forever.
- `--encoder` defaults to `ffv1`. See the measurements below for why.

`start` needs a connected headset: there is nothing to record without one.
`stop` and `status` deliberately do not — that is exactly the case where a
session died mid-take and the bundle still has to be finished and reported.

`stop` is asynchronous, like the recorder's: the encoders are still muxing when
it returns and the manifest has not been written yet. `wivrnctl` polls `status`
for up to 30 s and prints the bundle path once the take settles. Over D-Bus the
method is `io.github.wivrn.Server.TakeCommand(ssus) -> (ssstt)`.

## The bundle contract

A take produces one directory named `<take_id>.hypxrtake`:

```
hypxrtake-YYYYMMDD-HHMMSS-mmm.hypxrtake/
  manifest.json
  telemetry.jsonl
  clock.jsonl
  overlay/eye0.mkv      overlay/eye0.ffmpeg.log
  overlay/eye1.mkv      overlay/eye1.ffmpeg.log
  audio/app.flac        audio/app.json        audio/app.ffmpeg.log
```

**`manifest.json` is written last, and only when the bundle is complete.** A
manifest present means nothing is still being written into that directory; a
take killed mid-flight leaves a directory with no manifest and nothing has to be
guessed about it. The rule that decides whether it may be written is
`take_manifest_refusal()` in `common/hypxr_take_bundle.cpp`, and it is unit
tested.

### `manifest.json`

```json
{
  "take_id": "hypxrtake-20260817-101112-007",
  "host": {"git_desc": "v26.6.2", "protocol_version_hex": "0x593b34ecc1a02b60", "tree_commit": "38a8cdfe"},
  "sources": {"overlay": true, "app_audio": true, "cameras": false, "mic": false},
  "overlay": {"width": 2064, "height": 2208, "format": "rgba", "encoder": "ffv1", "target_hz": 45, "eye_count": 2},
  "notes": []
}
```

`cameras` and `mic` are present and `false` so a reader written against the full
Phase-2 bundle does not have to special-case a Phase-1 take. `notes` carries the
things that happened during the take: a session that went away, an encoder that
exited badly, the split between decimated and dropped frames.

### `telemetry.jsonl`

One object per **composited** frame, one line each, in order:

```json
{"t_host_ns":123456789012345,"frame":42,
 "eyes":[{"pose":{"pos":[-0.032,1.6,0],"quat":[0,0,0,1]},"fov":{"l":-0.9,"r":0.9,"u":0.85,"d":-0.95}},
         {"pose":{"pos":[0.032,1.6,0],"quat":[0,0,0,1]},"fov":{"l":-0.9,"r":0.9,"u":0.85,"d":-0.95}}],
 "stage_correction":null,"blend_mode":"alpha"}
```

- `t_host_ns` — host `CLOCK_MONOTONIC` (`os_monotonic_get_ns()`), the same clock
  family the stream timestamps come from before `clock_offset::to_headset()`
  maps them into headset time.
- `frame` — composited-frame index within the take, from 0, gap-free.
- `eyes` — the **stamped** render pose and fov, i.e. the values
  `compositor::log_stamped_fov()` observes and the client actually reprojects
  into. Quaternion order is `x, y, z, w` (OpenXR order). Fov angles are radians.
- `stage_correction` — the accumulated `wivrn_session::stage_correction` as a
  pose, or `null` when the runtime has never moved STAGE under this session.
  Recorded even though the correction is ingress-only, because the compositor
  needs the tracking-origin story, not just the poses.
- `blend_mode` — `"alpha"` or `"opaque"`.
- `"dropped": true` appears **only** on frames whose pixels are not in the
  video. That is the one field the offline compositor must branch on:

> **The alignment rule.** The n-th frame of `overlay/eyeN.mkv` is the n-th
> telemetry record *without* `"dropped": true`. That record's `t_host_ns` is the
> authoritative timestamp of that video frame.

A frame carries `dropped` for either of two reasons — decimation to
`--overlay-hz`, or no free readback slot — and the manifest note gives the
totals. From the compositor's point of view they are the same thing: this frame
has no pixels.

Why the rule and not the container's own timestamps: Matroska's TimestampScale
is 1 ms, and a raw-video pipe carries no per-frame pts, so `eyeN.mkv` gets a
uniform nominal timeline at `target_hz` (verified: pts 0, 22, 44, 67, 89, 111 ms
at 45 Hz). That is good enough to seek by and *not* good enough to align by.
`telemetry.jsonl` is the timeline.

### `clock.jsonl`

Sampled about once a second while a headset is connected:

```json
{"t_host_ns":123456789012345,"offset_ns":-123456789,"rtt_us":4200}
```

`offset_ns` is `device_clock - host_clock` exactly as WiVRn's timesync estimator
has it (`clock_offset::b`, where `headset = server + b`). Only *stable*
estimates are written — a gap says "no answer here" more honestly than a wrong
number. `rtt_us` is the kernel's smoothed round trip of the control connection
(`TCP_INFO`), or `null` when the kernel will not answer for one.

### `overlay/eye{0,1}.mkv`

RGBA, lossless, **pre-foveation**: the composited eye buffers as they are handed
to the foveation pass, not the foveated stream image. Alpha is the overlay matte
in an `alpha_blend` session and is preserved bit-exact; it carries no transfer
function, while RGB is sRGB-encoded (the source views are sRGB, so the sampler
returns linear values and the shader re-encodes — the same conversion
`foveation.comp` does).

Encoders and what `ffprobe -show_streams` reports:

| `--encoder` | codec | `pix_fmt` |
|---|---|---|
| `ffv1` (default) | ffv1, level 3, `-g 1` intra-only, 24 slices | `bgra` |
| `png` | png, `-compression_level 1` | `rgba` |
| `utvideo` | utvideo | `gbrap` |

All three keep the alpha channel. `libx264rgb -qp 0` was measured for reference
and is **not offered**: it only accepts `rgb24`/`bgr0`/`bgr24`, so it throws away
the matte — the one thing the offline compositor cannot recompute.

### `audio/app.flac` + `audio/app.json`

The application audio tapped where the host still has pristine PCM, before the
packet exists.

```json
{"start_t_host_ns":1000000000,"sample_rate_hz":48000,"channels":2,"frames_written":63960,"frames_dropped":12}
```

`start_t_host_ns` is the host monotonic stamp of the first chunk that reached
the tee; the track is contiguous from there, so `start + frame/rate` places every
sample on the same timeline as the telemetry. `frames_dropped` counts frames the
tee could not accept — a counted hole, never a torn frame. When no audio ever
arrived, no flac and no sidecar are written and `manifest.sources.app_audio` is
`false`; that flag is the authority.

## The taps, and why they are safe

| Tap | Where | Why it is safe |
|---|---|---|
| Overlay pixels | `server/compositor/compositor.cpp:504` — `take_record()`, after `cmd.writeTimestamp(..., 2)` and before `cmd.end()` | Samples exactly the `src` views the foveation pass is given, in the same `eShaderReadOnlyOptimal` layout, through a sampler of the same shape. It adds no new access to anyone else's images, and it is after the last timestamp query so it cannot pollute the numbers the compositor reports for its own work. |
| Readback submit | `server/compositor/compositor.cpp:527` — `take_publish()`, immediately after the compositor's own `submit2` | A second submission that waits on the same timeline value the encoders wait on, signals its own fence, and that **nothing waits for**. The frame thread's existing `waitSemaphores` is unchanged. |
| Stamped pose / fov | same `take_publish()`, from `view_info.pose` / `view_info.fov` | The values already computed for the stream; this only copies them. These are the same values `log_stamped_fov()` (the `fov_watch` instrumentation) observes. |
| STAGE correction | `wivrn_session::stage_correction_snapshot()`, `server/driver/wivrn_session.cpp:831` | Atomic fast path first: when the runtime has never moved STAGE (the usual case) it returns without taking the lock. The lock is only ever taken while a take is recording. |
| Application audio | `server/audio/audio_pipewire.cpp:513` (`speaker_process`) and `server/audio/audio_pulse.cpp:348` (`run_speaker`) | Before `session.send_control(audio_data{...})`, which is the packetize/hand-off point. The tee never waits: it `try_lock`s and drops the chunk on contention. It is strictly cheaper than the TCP `send()` the same callback already performs. |
| Clock series | `wivrn_session::run_net()`, right after `connection->poll()` | Network thread, out of the frame path. Guarded by `hypxr_take::active()` and rate limited to ~1 Hz inside. |

**The cost when no take is running is one relaxed atomic load** —
`hypxr_take::active()` — and a `[[likely]]` branch, at each of those sites.

### Lifetimes

The take object deliberately outlives the session. `wivrn_session` and its
compositor are destroyed when the headset disconnects; the bundle still has to be
finished, so the take is a process-global in the driver process and the
compositor merely feeds it. Concretely:

- The GPU ring (`hypxr_take_capture`) belongs to the compositor's frame thread.
  It is created lazily on the first frame of a take and dropped when the take
  ends — but **only once its own encoder threads have closed**, so the frame
  thread never joins a thread that is blocked writing into ffmpeg.
- The two eye-encoder threads wind *themselves* down when they see
  `hypxr_take::stop_requested()`. That is what lets `take stop` finish a bundle
  when no frames are arriving at all, which is exactly the case where the
  session died.
- When the overlay ends while the take is still recording, the take stops itself
  and says so in `manifest.notes`.
- Control is `wivrnctl` → D-Bus (main process, GLib loop) → the existing
  `to_monado`/`from_monado` Unix-datagram socket → the driver process. Those
  packet variants are **not** part of `protocol_version`, which is
  `std::variant<from_headset::packets, to_headset::packets>` only. Take commands
  are answered from all three places the driver reads that socket — during a
  session, while waiting to reconnect, and during the handshake.

### What a take costs while it runs

At 2064×2208 per eye (36.5 MB per captured frame-pair):

- **219 MB** of buffers — 3 ring slots × (device-local staging + host-visible
  cached readback) — allocated at the first captured frame, freed when the take
  ends. Nothing is allocated while idle.
- **1.64 GB/s** of GPU→host transfer at 45 Hz (3.28 GB/s at 90 Hz), on a
  submission nothing waits for.
- Four threads: two eye encoders, one sidecar (telemetry + clock), one audio.
- Queue depths: 3 frame slots, 4096 telemetry records (~45 s at 90 Hz), 4096
  clock records, 2 s of PCM. All bounded, all drop-oldest, all counted.

## Measured throughput

Measured on this host (24 threads, ffmpeg n8.1.2), feeding synthetic 2064×2208
RGBA frames through the *same* ffmpeg command lines the take uses, two eyes
encoding concurrently, so the numbers are per eye with the other eye running.
Two content models, because lossless codecs are entirely content-bound:

- **easy** — an alpha-blend overlay as HypXRland actually produces one: mostly
  fully transparent, three static-textured monitor rectangles that move, one
  bright moving block.
- **hard** — pessimistic: the same rectangles filled with per-frame dithered
  gradients, plus a large semi-transparent tinted panel over the middle of the
  frame, so very little of it is exactly zero.

| encoder | content | threads/eye | fps per eye | disk, both eyes | compression |
|---|---|---|---|---|---|
| ffv1 | easy | 8 | **41.0** | 1.65 GB/min | 54× |
| ffv1 | easy | 12 | 44.8 | 1.81 GB/min | 54× |
| ffv1 | hard | 8 | **30.8** | 5.21 GB/min | 12.9× |
| ffv1 | hard | 10 | 32.9 | 5.57 GB/min | 12.9× |
| ffv1 | hard | 12 | 33.9 | 5.74 GB/min | 12.9× |
| ffv1 `-coder 0` | hard | 6 | 36.8 | 7.42 GB/min | 10.9× |
| png `-compression_level 1` | easy | 10 | **92.2** | 2.44 GB/min | 83× |
| png `-compression_level 1` | hard | 10 | 62.1 | 15.63 GB/min | 8.7× |
| utvideo | hard | 6 | 52.0 | 23.96 GB/min | 4.8× |
| libx264rgb `-qp 0` | easy | 8 | 110.7 (single eye) | 0.17 GB/min | 733× — **no alpha** |

Conclusions, which is why the defaults are what they are:

1. **`--overlay-hz 45` is the right default.** ffv1 tops out near 34 fps/eye on
   pessimistic content and does not scale past ~10 threads per eye (30.8 → 33.9
   going from 8 to 12). It cannot sustain 90 Hz on any content, and it only just
   reaches 45 Hz on easy content. At 45 Hz a take is honest about it: the frames
   it cannot encode are counted, marked in telemetry, and reported.
2. **ffv1 is the right default encoder**, not for speed but for disk. png is
   1.5–2× faster and is the only option that literally reports `rgba`, but on
   hard content it writes 15.6 GB/min against ffv1's 5.2. A take is minutes long
   and this host has tens of gigabytes free; the encoder that runs out of disk
   first is not the faster one.
3. **`--encoder png` is the right choice when frame rate matters more than
   disk** — 62 fps/eye on hard content, 92 on easy, i.e. genuinely 90 Hz-capable
   for typical overlay content, at 3× the bytes.
4. **`libx264rgb -qp 0` is disqualified, not slower.** It is by far the fastest
   and smallest, and it cannot carry alpha at all. It is listed only so the
   question is not asked again.

The GPU readback cost is not in this table: it needs a headset. It is
instrumented instead — a readback that does not complete logs, a frame with no
free slot is counted, and both show up in `manifest.notes` and in
`wivrnctl take status`.

## Attended checklist

With the headset on and a HypXRland session streaming:

```sh
wivrnctl take start                     # or: --overlay-hz 90 --encoder png
# wave the monitors around, drag a window, play something with sound,
# turn your head enough to move the periphery, for ~30 s
wivrnctl take stop                      # prints the bundle path once it settles
```

Then, on the bundle:

1. **It is complete.** `manifest.json` exists. If it does not, the take never
   finished and everything else in the directory is suspect by construction.
2. **Telemetry lines ≈ frames.**
   ```sh
   wc -l telemetry.jsonl
   grep -c '"dropped":true' telemetry.jsonl
   ffprobe -v error -select_streams v:0 -count_frames \
           -show_entries stream=nb_read_frames -of csv=p=0 overlay/eye0.mkv
   ```
   `lines - dropped` must equal the decoded frame count, for both eyes.
   `lines` should be about `session_seconds × refresh_rate`, and
   `lines - dropped` about `session_seconds × overlay_hz`.
3. **Alpha is present and is a real matte.**
   ```sh
   ffprobe -v error -select_streams v:0 -show_entries stream=codec_name,pix_fmt,width,height overlay/eye0.mkv
   ```
   must report `bgra` (ffv1), `rgba` (png) or `gbrap` (utvideo) — never a plain
   `yuv420p`. Then check it is not a constant 255:
   ```sh
   ffprobe -v error -f lavfi -i "movie=overlay/eye0.mkv,extractplanes=a,signalstats" \
           -show_entries frame_tags=lavfi.signalstats.YMIN,lavfi.signalstats.YMAX -of csv=p=0 | head
   ```
   should show `0,255` on frames where monitors are visible over passthrough.
4. **The eyes differ.** `eye0.mkv` and `eye1.mkv` must not be byte-identical:
   `cmp overlay/eye0.mkv overlay/eye1.mkv` should report a difference. Identical
   files mean the per-eye source rects were wrong.
5. **The pose track moves.** `jq -c '.eyes[0].pose.pos' telemetry.jsonl | uniq | head`
   should show the head moving when you moved. `blend_mode` should read `alpha`
   throughout a HypXRland session.
6. **Audio is there and in sync.** `ffprobe audio/app.flac` reports 48 kHz and
   the channel count; the duration should match the take's wall length.
   `audio/app.json`'s `frames_dropped` should be 0 or very small. By inspection:
   ```sh
   ffplay -i audio/app.flac
   ```
   and check that a sound you made lands where you remember it.
7. **pts sanity.** `ffprobe -select_streams v:0 -show_entries frame=pts_time -of csv=p=0 overlay/eye0.mkv | head`
   should step by `1/overlay_hz`, to millisecond rounding. This is a *nominal*
   timeline (see the alignment rule above); the check is that it is uniform and
   the right rate, not that it equals `t_host_ns`.
8. **Notes.** Read `manifest.json`'s `notes`. A take with a large
   frames-without-video count on easy content means the encoder could not keep
   up; try `--encoder png` or a lower `--overlay-hz`.

Also worth doing once, deliberately: **start a take, then power the headset
off.** The take should stop itself, `manifest.notes` should say the overlay
capture ended because the session went away, and `wivrnctl take status` should
still report the finished bundle.

## Deferred

- **Camera and mic sources (Phase 2).** `manifest.sources.cameras` and `.mic`
  are already in the contract, and already `false`.
- **Grade B — per-monitor screencopy + layout telemetry** (research 27 §S2). The
  quad poses/sizes/visibility are not yet in `telemetry.jsonl`; only the stamped
  per-eye render pose is. Adding them is cheap and should happen before the
  re-renderer needs them.
- **Exact per-frame container timestamps.** Would need a muxer that carries
  nanoseconds and an input format that carries per-frame pts — neither
  Matroska's 1 ms TimestampScale nor a raw-video pipe can. `telemetry.jsonl` is
  the timeline instead; this is a documented property of the format, not a bug
  to fix later.
- **GPU readback throughput on real hardware.** Instrumented, not yet measured;
  it needs an attended session.
- **Bundle transfer.** A take is gigabytes. `recorder pull` moves files *from*
  the headset; moving a bundle *to* another machine is out of scope here.
- **`take start` while another take is finalizing** returns the old take's
  report rather than starting a new one. Poll `status` until it is `idle`.
