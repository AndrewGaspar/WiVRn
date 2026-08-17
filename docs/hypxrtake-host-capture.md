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
  "overlay": {"width": 2064, "height": 2208, "format": "rgba", "alpha": "premultiplied", "encoder": "ffv1", "target_hz": 45, "eye_count": 2},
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
 "head":{"pos":[0,1.62,-0.25],"quat":[0,0.3826834,0,0.9238795]},
 "eyes":[{"pose":{"pos":[-0.032,1.6,0],"quat":[0,0,0,1]},"fov":{"l":-0.9,"r":0.9,"u":0.85,"d":-0.95}},
         {"pose":{"pos":[0.032,1.6,0],"quat":[0,0,0,1]},"fov":{"l":-0.9,"r":0.9,"u":0.85,"d":-0.95}}],
 "stage_correction":null,"blend_mode":"alpha",
 "quads":[{"index":0,"name":null,
           "pose":{"pos":[-0.6,0,-1.4],"quat":[0,0,0,1]},"size":[1.2,0.675],
           "visibility":"both","view_space":false,
           "swapchain":1,"image":2,"array_layer":0,"rect":[0,0,1920,1080]}]}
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

  > **Ruling, pinned here so it is not re-derived: this value is informational.
  > Do not apply it to anything in the bundle.** Post-`38a8cdfe` the correction
  > is ingress-only — it is applied by parking the WiVRn tracking origin, which
  > every streamed device hangs off, so every pose downstream of it, including
  > the `head` and `eyes` poses in this record, is *already* in the corrected
  > frame. There is deliberately no egress half; rotating the stamped poses by
  > this value on the way out was the periphery-clip bug that `38a8cdfe` fixed.
  > It is recorded because the compositor needs the tracking-origin story — how
  > many times the runtime moved STAGE, when, and by how much — not because
  > anything is left to be applied.

- `head` — the head pose, in the same tracking space as the eye poses, sampled
  for the same frame from the same source the squash path uses
  (`wivrn_hmd::get_view_poses()`'s head relation). Recorded rather than
  approximated as the eye midpoint: the midpoint is off by the eye-relation
  offset, and every quad pose in the record hangs off this pose.
- `blend_mode` — `"alpha"` or `"opaque"`.
- `quads` — every quad composition layer this frame composited, in submission
  order, back to front. Always present; empty on the fast path, where the frame
  is a single projection layer and there is nothing to re-render. This is the
  Grade B record (research 27 §S2): content plus placement, so the offline
  compositor can eventually re-render the layers itself at any resolution
  instead of reprojecting the matte they were baked into. Per quad:
  - `index` — position in the frame's layer list. This is the composition
    order and nothing else in the bundle carries it.
  - `name` — always `null` today. Nothing in an OpenXR composition layer or
    swapchain names it: there is no debug name, no application-supplied string
    and no output tag reaching the compositor. The field exists so readers can
    be written against it now rather than against its absence.
  - `pose` — **head-relative** (see the spaces section below).
  - `size` — width and height in metres.
  - `visibility` — `"both"`, `"left"`, `"right"` or `"none"`.
  - `view_space` — `true` when the layer is locked to the head (the
    application submitted it in `XR_REFERENCE_SPACE_TYPE_VIEW`) and its pose
    is meant to stay head-relative. `false` when the head-relative pose is an
    artefact of submission and gets re-anchored to the head's live pose at
    composite time. Getting this backwards leaves a layer glued to the viewer
    that should be nailed to the room, or the reverse.
  - `swapchain`, `image`, `array_layer`, `rect` — which pixels the frame drew
    from. `swapchain` is a small id assigned in order of first appearance
    within the take; OpenXR swapchains carry no identity of their own, so one
    is invented from the compositor-side object's address. It is stable for as
    long as the application keeps the swapchain alive, and *not* stable across
    a reconnect. `rect` is `[x, y, width, height]` in texels.

  Recording every quad every frame costs a few hundred bytes per frame against
  gigabytes per minute of RGBA, which is why it is unconditional.
- `"dropped": true` appears **only** on frames whose pixels are not in the
  video. That is the one field the offline compositor must branch on:

> **The alignment rule.** The n-th frame of `overlay/eyeN.mkv` is the n-th
> telemetry record *without* `"dropped": true`. That record's `t_host_ns` is the
> authoritative timestamp of that video frame.

A frame carries `dropped` for either of two reasons — decimation to
`--overlay-hz`, or no free readback slot — and the manifest note gives the
totals. From the compositor's point of view they are the same thing: this frame
has no pixels.

#### Spaces — read this before using any pose

There are **two** spaces in a telemetry record, and mixing them up is the kind
of mistake that produces a composite which looks almost right.

| Field | Space |
|---|---|
| `head` | the client's `XR_REFERENCE_SPACE_TYPE_STAGE` — the WiVRn tracking origin |
| `eyes[].pose` | the same STAGE space |
| `quads[].pose` | **head-relative** |
| `stage_correction` | informational only; see above |

`head` and `eyes` are in the space the client reprojects into:
`client/scenes/stream.cpp` submits the streamed frame as a projection layer in
`application::space(xr::spaces::world)`, and that space is created as
`XR_REFERENCE_SPACE_TYPE_STAGE` (`client/application.cpp:1351`), with
`pose[i] = view_info.pose[i]` passed through verbatim. `head` comes from the
`out_head_relation` of the same `wivrn_hmd::get_view_poses()` call the squash
path makes, which `pose_list` maintains in the tracking origin.

`quads[].pose` is **not** in that space. OpenXR's state tracker re-expresses
every composition layer pose relative to the head device before the compositor
sees it — `handle_space()` in `oxr_session_frame_end.c` computes
`T_head_layer = inverse(T_space_head) · T_space_layer` — whatever reference
space the application actually used. So:

```
quad_in_stage = head ∘ quad.pose      # when view_space is false
quad_stays_head_relative = quad.pose  # when view_space is true
```

This is exactly why `head` is recorded rather than approximated as the midpoint
of the two eyes: every quad in the record hangs off it, and the midpoint is
wrong by the eye-relation offset.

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

#### Alpha association: `premultiplied`

`manifest.overlay.alpha` is `"premultiplied"`. This was read out of the blend
pipeline, not assumed, because the offline compositor cannot tell from the
pixels and gets a visibly wrong result either way — recording `straight` when
the truth is premultiplied double-multiplies the overlay against passthrough.
The evidence, in the order it settles the question:

1. **The squash path is premultiplied unconditionally.** It runs monado's
   `layer.comp`, whose accumulator starts at `vec4(0,0,0,0)` and blends
   `accum.rgb = accum.rgb * (1 - src.a) + src.rgb` — Porter-Duff OVER written
   in premultiplied form. A layer that declares itself *unpremultiplied* takes
   the other branch, `mix(accum.rgb, rgba.rgb, rgba.a)`, which multiplies the
   source by its own alpha on the way in. Either way the accumulator holds
   `colour · alpha`, and it is never divided by `accum.a` before being stored.
   WiVRn does honour the flag here: `layer_squasher.cpp:694` sets
   `ubo.layers[i].layer_data.unpremultiplied_alpha = is_layer_unpremultiplied(...)`.
2. **The fast path forwards the application's own image, and OpenXR's default
   is premultiplied.** `XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT` is an
   opt-*out*; unset — the normal case — means "my colour already carries
   alpha". Also, without `XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT`
   monado hands the compositor a view whose alpha is swizzled to a hard 1.0
   (`comp_swapchain.c`'s `no_alpha_components`), and at α=1 the two conventions
   are numerically identical.
3. **The client says the same thing out loud.** `client/shaders/reprojection.glsl`
   does `outColor.rgb /= outColor.a` on the received frame before using it.
   Dividing by alpha only makes sense if what arrived was colour times alpha.
   The client also never sets the unpremultiplied bit on the layer it submits.

**Transfer-function order matters.** The multiply happens in *linear* light and
the sRGB encode is applied afterwards, so a byte in the file is
`srgb_encode(colour_linear · alpha)`, not `srgb_encode(colour_linear) · alpha`.
Undoing the association means linearising first, then dividing, then
re-encoding — which is the order the client's shader uses too.

**The one case where the manifest would be lying, and what the take does about
it.** On the fast path WiVRn never reads the unpremultiplied bit. An
application that submits a *single* projection layer with both
`UNPREMULTIPLIED_ALPHA` and `BLEND_TEXTURE_SOURCE_ALPHA` therefore streams
straight alpha while the manifest says premultiplied. (Adding a second layer to
that same application would silently switch it to premultiplied, via the squash
path — arguably a WiVRn bug in its own right, and out of scope here.) The take
detects exactly that combination and writes a note into `manifest.notes` saying
those frames are straight. A bundle that misdescribes its own pixels quietly is
worse than one that says it noticed.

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
5. **The pose track moves.** `jq -c '.head.pos' telemetry.jsonl | uniq | head`
   should show the head moving when you moved, and `jq -c '.eyes[0].pose.pos'`
   should track it about 3 cm to one side. `blend_mode` should read `alpha`
   throughout a HypXRland session.
6. **The quads are there and they are the monitors.**
   ```sh
   jq -c '.quads | length' telemetry.jsonl | sort | uniq -c
   jq -c '.quads[] | {swapchain, size, view_space}' telemetry.jsonl | sort -u
   ```
   The count should equal the number of XR monitors you had open, and change
   when you open or close one. Each distinct monitor should have its own stable
   `swapchain` id and a plausible metre size. `view_space` should be `false` for
   monitors placed in the room and `true` only for anything deliberately
   head-locked. Move one monitor and confirm its `pose.pos` changes while the
   others' do not — remembering the pose is head-relative, so they all move when
   *you* move.
7. **Audio is there and in sync.** `ffprobe audio/app.flac` reports 48 kHz and
   the channel count; the duration should match the take's wall length.
   `audio/app.json`'s `frames_dropped` should be 0 or very small. By inspection:
   ```sh
   ffplay -i audio/app.flac
   ```
   and check that a sound you made lands where you remember it.
8. **pts sanity.** `ffprobe -select_streams v:0 -show_entries frame=pts_time -of csv=p=0 overlay/eye0.mkv | head`
   should step by `1/overlay_hz`, to millisecond rounding. This is a *nominal*
   timeline (see the alignment rule above); the check is that it is uniform and
   the right rate, not that it equals `t_host_ns`.
9. **Notes.** Read `manifest.json`'s `notes`. A take with a large
   frames-without-video count on easy content means the encoder could not keep
   up; try `--encoder png` or a lower `--overlay-hz`.

Also worth doing once, deliberately: **start a take, then power the headset
off.** The take should stop itself, `manifest.notes` should say the overlay
capture ended because the session went away, and `wivrnctl take status` should
still report the finished bundle.

## Deferred

- **Camera and mic sources (Phase 2).** `manifest.sources.cameras` and `.mic`
  are already in the contract, and already `false`.
- **Grade B — per-monitor screencopy.** The *placement* half is now recorded
  (`quads` above), which was the irreversible part: a quad pose not written down
  on the frame it belonged to cannot be recovered from anything else. The
  *content* half — screencopying each XR monitor's headless output so the
  re-renderer has pixels at arbitrary resolution rather than the eye buffer's —
  is still to do, and can be added to old takes' successors without invalidating
  these ones.
- **Layer types other than quad.** Cylinder and equirect2 layers go through the
  same squasher and are not in `quads`. HypXRland submits quads; a client that
  used the others would have them silently missing from the Grade B record. The
  record has a per-entry shape that can carry them when something needs it.
- **A name for a quad.** There is genuinely nothing to record: no OpenXR
  composition layer or swapchain carries a debug name, an application string or
  an output tag, and neither monado nor WiVRn adds one. `name` is `null` and
  will stay so until some channel — an xdg-tag-style side band from HypXRland,
  most likely — provides one. Until then a monitor is identified by its
  `swapchain` id, which is stable within a session.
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
