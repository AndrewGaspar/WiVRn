# HypXR Recorder: Quest 3 MediaProjection truth probe

This feature-gated probe answers whether Meta Horizon's MediaProjection output
is suitable for a wearer-view `hypxrrecorder` backend. It records video only,
and it never reuses a previous capture-consent result.

Every start command displays the Horizon system consent UI. Android does not
allow a previous MediaProjection consent token to be reused for a new capture.

The same APK also carries a second, independent tier — the **device-side take**,
which records the headset's own passthrough cameras and its raw microphone
instead of the composited screen. It is described under *Device-side take*
below; everything up to that point is about the MediaProjection recorder, and
the two share only an output directory and the machinery that transfers it.

## Build

Build the customized client with the probe explicitly enabled:

```sh
./gradlew assembleReleaseDebuggable -Phypxr_recorder_probe=ON
```

The guarded defaults are 1920 pixels wide (aspect-preserving), 30 fps, and
8 Mbit/s. They deliberately avoid asking the Quest to encode its full
4128x2208 system-capture surface at 60 fps while WiVRn is also decoding and
compositing. These build flags remain the *default* for every recording; a
host can override them per recording with `wivrnctl recorder start --width
--fps --bitrate`, described under *Filming mode & capture tuning*. Development
overrides are available for characterization:

```sh
./gradlew assembleReleaseDebuggable -Phypxr_recorder_probe=ON \
    -Phypxr_recorder_max_width=2560 \
    -Phypxr_recorder_frame_rate=60 \
    -Phypxr_recorder_bit_rate=16000000
```

Do not install it unattended. Installing replaces the running WiVRn client and
the system consent flow must be accepted in the headset.

Install the probe build with ADB while the headset is doffed or WiVRn is not in
an active immersive session:

```sh
adb install -r \
    build/outputs/apk/releaseDebuggable/wivrn-wt-hypxrrecorder-releaseDebuggable.apk
```

`adb install` is required for this development APK installation. It is not
required for subsequent `wivrnctl recorder` control. Keep a copy of the
previously installed APK before replacement so client rollback does not depend
on rebuilding an unknown revision.

## WiVRn control channel

While the headset is connected to WiVRn, recording can be controlled from the
host without USB debugging or an ADB connection:

```sh
wivrnctl recorder start
# Accept the visible system capture prompt in the headset.
wivrnctl recorder status
wivrnctl recorder stop
```

`start` reports `waiting for headset consent` only after the headset accepts
the control request and launches the dedicated consent Activity. It does not
mean capture has started. Use `status`; only a `recording` state confirms that
the encoder and MediaProjection session reached the active state.

`stop` waits for the recorder to settle before it prints anything, so the
`output:` path it reports is the finished `.mp4` and not the `.mp4.partial`
name the muxer was still writing when the command was accepted. If the
recorder has not settled within ten seconds, `stop` says so instead of
reporting a path; poll `wivrnctl recorder status` for the final file. While a
capture is running, `status` deliberately reports the `.partial` path: that is
the file that exists at that moment, and the one a crash would leave behind.

The command travels over the paired WiVRn TCP control connection. The server
correlates each request with the headset response and returns a nonzero exit
status for a disconnected headset, an APK without recorder support, disabled
WiVRn encryption, a rejected request, an Android control or asynchronous
capture failure, or a response timeout. Asynchronous failure state is persisted
by the recorder process and returned by `status`. `stop` is idempotent: stopping
an already-idle recorder succeeds.

The state printed by a successful command is one of `idle`,
`requesting_consent`, `starting`, `recording`, or `stopping`. A successful
`status` may also print detail text and an `output:` path. A rejected consent or
persisted asynchronous failure is a command failure, even though the recorder
has recovered to `idle`; the CLI exits nonzero and the D-Bus error retains the
detail and any partial/final output path. A server/driver exit, headset
disconnect, send failure, unsupported client, disabled encryption, or the
five-second response timeout also completes the pending D-Bus request with an
error rather than leaving `wivrnctl` waiting indefinitely.

Control-channel encryption is mandatory for recorder commands. WiVRn currently
authenticates the headset public key to the host, but the client does not pin a
long-lived host key. Do not describe this as mutual host authentication. The
system capture-consent prompt remains the user-authorizing boundary for every
new recording.

The recorder components live in the package-private `:hypxrrecorder` process.
The connected native client reaches that process through a private same-UID
Android provider; it does not deliver a recorder Intent to, relaunch, or
foreground the immersive `MainActivity`. Only the unavoidable consent Activity
and Horizon's system UI displace XR focus.

ADB is still required to read device logs, and to install a development APK.
It is no longer required to get recordings off the headset.

## Transferring recordings

```sh
wivrnctl recorder list
wivrnctl recorder pull hypxr-20260814-163301-123.mp4
wivrnctl recorder pull --latest --out ~/Videos/vr
wivrnctl recorder pull --latest --while-streaming
```

`list` shows every capture in the recorder output directory with its size,
modification time, and whether it is finished. A capture that is still running
appears with its `.mp4.partial` name and the state `in progress`; it cannot be
pulled. Stop the recorder first.

`pull` transfers one recording over the same encrypted control connection the
recorder commands use, and brings the matching `.json` sidecar along when the
headset has one. The default output directory is `~/Videos`, created if it is
missing. Output is written to a hidden `.<name>.part` file and renamed to the
final name only after the host has checked the size and the SHA-256 the
headset computed while it read the file. A pull that fails therefore never
leaves a file under the real name, and `pull` refuses to overwrite a recording
that is already in the output directory.

An interrupted transfer resumes. The partial download is kept, and the next
`pull` of the same recording asks the headset to start from where it stopped.
Resume is safe rather than merely fast: the headset hashes the whole file even
when it only sends the tail, so a partial download left over from a different
or damaged file can only fail the checksum, never produce a bad recording. On
a checksum failure the partial file is discarded and the next pull starts over.

### Pacing

The control connection shares the radio with pose, video and audio traffic. A
bulk transfer during an active session is airtime the video stream needed.

- When no video is going out, a pull runs at full rate: 256 KiB chunks, back to
  back.
- When video is going out, a pull is refused with `headset is streaming; pull
  after the session goes idle, or pass --while-streaming to trickle`.
- With `--while-streaming`, the transfer is throttled to 16 KiB every 40 ms,
  about 400 kB/s, and the headset yields between chunks.

The decision is made in the WiVRn driver process, which is the side that knows:
the encoders stamp a timestamp every time a frame starts going out, and video
counts as active for one second after the last frame. A session that starts or
ends in the middle of a transfer re-paces it in place, without restarting it.

### Security

The host never sends a filesystem path to the headset. It sends a bare
recording name, which must match `hypxr-YYYYMMDD-HHMMSS-mmm[-N].mp4` or the
same stem with `.json`. That whitelist is checked on the host before the
request is sent and again on the headset before anything is opened; no
directory separator, dot segment, absolute path or `.partial` name can satisfy
it. The headset opens the name relative to its own recorder output directory
with `O_NOFOLLOW` and refuses anything that is not a regular file, so a
symbolic link planted in that directory cannot be used to read elsewhere.

Recorder transfers inherit the recorder control channel's requirement for an
encrypted connection, and the same caveat: WiVRn authenticates the headset key
to the host, and the client does not pin a long-lived host key.

### Failure handling

- A disconnect mid-transfer fails the `wivrnctl` call, closes the file on the
  host, and leaves the recorder in a state where the next `pull` resumes. The
  headset's transfer worker stops on its own when the socket dies.
- A transfer that goes silent for thirty seconds is dropped by the server,
  which also tells the headset to stop sending. Progress, not total duration,
  is what keeps a request alive, so a legitimately slow trickle never times
  out.
- Only one transfer runs at a time; a second `pull` is refused rather than
  queued.
- Interrupting `wivrnctl` does not stop the transfer. The server has no way to
  hear about it, so the download runs to completion and the file lands in the
  output directory; a later `pull` of the same recording then reports that it
  already exists.

### Protocol compatibility

The list and pull messages are new protocol alternatives, so the protocol
version hash changed:

| Tree | `wivrn::protocol_version` |
|---|---|
| Recorder control only (`1f4b5eda`) | `0x9c52e80c7d1e13a6` |
| With list and pull (`25cc11af`) | `0x593b34ecc1a02b60` |
| With capture settings on `recorder start` | `0x3b611d6105609e5c` |
| With the device-side take | `0x31fb598ecb986230` |

A client and a server from different sides of this change refuse each other at
the handshake with an incompatible-version error. Deploy the APK and the host
server as a pair.

## ADB fallback controls

For the default local application ID:

```sh
package=org.meumeu.wivrn.local
consent_activity=org.meumeu.wivrn.HypxrRecorderConsentActivity
command_receiver=org.meumeu.wivrn.HypxrRecorderCommandReceiver
output=/sdcard/Android/data/$package/files/Movies/HypXRRecorder

adb shell am start -n "$package/$consent_activity"
# Accept the visible system capture prompt in the headset.

adb shell cat "$output/status.json"
adb shell am broadcast -n "$package/$command_receiver" \
    -a org.meumeu.wivrn.HYPXR_RECORD_STOP
```

Recorder commands must never be delivered to `MainActivity`. It is the live
immersive `NativeActivity`; foregrounding its `singleTask` instance changes
Quest OpenXR focus/visibility and can make host overlays stop presenting.
Only the unavoidable system-consent step uses a dedicated short-lived
Activity. Status is a file read and stop is an explicit receiver command, so
neither operation foregrounds an Activity. Both exported development-control
components require Android's signature-level `DUMP` permission, which the ADB
shell holds but ordinary installed applications do not.

The consent Activity, command receiver, foreground service, codec, and encoder
drain all run in the package-private `:hypxrrecorder` process. They share the
probe state with one another but do not allocate or execute lifecycle work on
the immersive WiVRn client's process or Android main thread. A future product
version should still use a standalone companion APK so WiVRn's package-level
VR/XR metadata cannot affect recorder-control components.

The development-only wrapper runs the ADB fallback commands:

```sh
tools/hypxrrecorder-quest3 start
tools/hypxrrecorder-quest3 status
tools/hypxrrecorder-quest3 stop
tools/hypxrrecorder-quest3 pull
```

Android also displays an ongoing foreground-service notification with a Stop
action. Logs use the `HypxrRecorder` tag:

```sh
adb logcat -s HypxrRecorder
```

Completed MP4 files, JSON sidecars, crash-preserved `*.mp4.partial` files, and
`status.json` are discoverable at:

```text
/sdcard/Android/data/org.meumeu.wivrn.local/files/Movies/HypXRRecorder/
```

Pull them after stopping:

```sh
adb pull /sdcard/Android/data/org.meumeu.wivrn.local/files/Movies/HypXRRecorder/ ./HypXRRecorder/
```

The sidecar reports source and capture dimensions/density, AVC, requested
cadence/bit rate, encoded sample count, measured cadence, first/last-frame and
maximum-gap timing, virtual-display pause/resume counts, watchdog state,
elapsed time, and stop/error reason. It also reports the display mode and the
window metrics separately from the display metrics, the virtual display that
was created, and what the host asked for next to what it got; those fields are
described under *Filming mode & capture tuning*. An eight-second encoded-frame progress
watchdog finalizes the recording instead of leaving a silently wedged capture.
This watchdog proves only that MediaCodec is producing samples. It cannot
detect stale source pixels or packed-SBS escaping HypXRland's per-eye path; the
host invariants below remain mandatory.
The implementation keeps the `.partial` name until the muxer stops cleanly and
then renames it to `.mp4`.

## Filming mode & capture tuning

The recorder was written against the surface the system happened to hand it:
a 500x800 portrait view, passthrough included, which is Meta's default capture
view. That is not a filming format. Meta's capture stack can be told to hand
out something else -- up to a 3840x1920 side-by-side stereo surface -- through
debug system properties, and the whole question this section exists to settle
is whether those properties reach the MediaProjection path this recorder uses
or only Meta's own built-in recorder.

Nothing below has been run against a headset. The three parts exist so that
one attended session can answer it.

### The three parts

**1. Arming, host-side: `tools/hypxrrecorder-filming-mode`.** Meta's capture
geometry lives in `debug.oculus.*` system properties. They can only be written
from the ADB shell UID, a reboot clears them, and they are read when a capture
starts -- so they are armed before `wivrnctl recorder start`, not after. The
script never writes anything outside `debug.oculus.*`, and it reads every
property back and echoes it, because a property that silently did not take
would otherwise look exactly like a property the capture path ignored.

```sh
tools/hypxrrecorder-filming-mode show     # what is armed right now
tools/hypxrrecorder-filming-mode stereo   # both eyes, 3840x1920 side by side
tools/hypxrrecorder-filming-mode hd       # one eye, 1920x1920
tools/hypxrrecorder-filming-mode off      # back to the platform defaults
```

Every preset writes all six properties, so an armed state never depends on
what a previous run left behind:

| Property | Documented default | `hd` | `stereo` |
|---|---|---|---|
| `debug.oculus.screenCaptureEye` | not in Meta's table; community-reported as 0 left, 1 right, 2 both | `0` | `2` |
| `debug.oculus.capture.width` | `1024` | `1920` | `3840` |
| `debug.oculus.capture.height` | `1024` | `1920` | `1920` |
| `debug.oculus.capture.fps` | not in Meta's table; community-reported | cleared | cleared |
| `debug.oculus.capture.bitrate` | `5000000` | cleared | cleared |
| `debug.oculus.fullRateCapture` | `0` | `0` | `0` |

The defaults come from Meta's *Configure Android System Properties on Meta
Quest*, which also states that property changes do not persist over reboots.
It documents no way to unset a property, and Android's property service has
none: "off" therefore writes the empty string, which is what makes a reader
fall back to its built-in default, and is what a reboot achieves. The script
verifies each property reads back empty afterwards and fails loudly if it does
not.

`hd` is 1920x1920 because a Quest 3 eye view is close to square -- the per-eye
panel is 2064x2208 -- and because 1920x1920 is the same pixel count per eye as
the stereo preset, so the two presets put a comparable encode load on the XR2
and a judder difference between them means something.

`--source-fps` and `--source-bitrate` set `capture.fps` and `capture.bitrate`
instead of clearing them; `--full-rate 1` sets `fullRateCapture`. `--dry-run`
prints without writing.

**2. Runtime capture settings, over the control channel.** A recording's
width cap, cadence and bit rate no longer require rebuilding the APK:

```sh
wivrnctl recorder start --width 3840 --fps 60 --bitrate 24000000
```

Each option is independent and optional. An option that is not given is not
sent, and the recorder uses the value this APK was built with -- so plain
`wivrnctl recorder start` behaves exactly as it did, and the
`-Phypxr_recorder_max_width` / `-Phypxr_recorder_frame_rate` /
`-Phypxr_recorder_bit_rate` build flags remain the source of the defaults.

The same settings reach the ADB fallback path, for a session with no host
connection:

```sh
adb shell am start -n "$package/$consent_activity" \
    --ei hypxr-max-width-px 3840 --ei hypxr-fps 60 --ei hypxr-bitrate-bps 24000000
```

`--width` is a cap on the *capture*, not a demand: the recorder preserves the
source's aspect ratio and never upscales, so asking for 3840 while the source
is 500x800 still records 500x800.

**3. Capture robustness in the APK.** The virtual display is sized from the
source read when the recording starts, not from a value cached at process
start, because arming changes the source between recordings. It preserves the
source aspect ratio -- `VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR` letterboxes into a
display whose shape does not match, which costs pixels and lies about the
framing -- never upscales, and asks the encoder for its size limits and
alignment instead of assuming two-pixel alignment and unlimited size. If the
encoder refuses a size outright, capture area is given up rather than the
recording.

### Guarded bounds, and why they are what they are

A value sent from the host is clamped by the headset. The bounds are a judder
budget rather than a codec limit: while this capture is encoding, the same XR2
is decoding the WiVRn video stream and compositing it for the wearer, and the
wearer feels every millisecond the encoder takes.

| Setting | Bounds | Why |
|---|---|---|
| `--width` | 256 .. 3840 px | 3840 is the widest surface Meta's capture properties can produce (3840x1920 stereo); anything above it can only be an upscale |
| `--fps` | 1 .. 72 | 72 Hz is the lowest Quest 3 display rate; a capture faster than the display cannot show anything the wearer saw |
| `--bitrate` | 100 kbit/s .. 40 Mbit/s | 40 Mbit/s is what the community 3D-capture guides set `debug.oculus.capture.bitrate` to for 3840x1920, eight times Meta's documented 5 Mbit/s default, and already a large share of the headset's write bandwidth |

A clamp is not an error. The request is carried to the headset intact, clamped
there, logged to `logcat -s HypxrRecorder`, and recorded in the sidecar as
`requested_*` next to `effective_*`. A build-time default is deliberately not
clamped: it is a decision made by whoever built the APK, not an untrusted
value off the wire.

### What the sidecar now records

The `.json` next to a recording is the only forensic record of what the
headset did, so it reports every geometry the recorder could see rather than
only the one it used:

| Field | Meaning |
|---|---|
| `source_width`, `source_height`, `source_aspect` | the display's real metrics, read when this recording started |
| `density_dpi` | the density handed to the virtual display |
| `display_mode_width`, `display_mode_height`, `display_refresh_rate_hz` | the display's own mode, which need not agree with the metrics |
| `window_metrics_width`, `window_metrics_height` | what the window manager reports, which need not agree with either |
| `width`, `height`, `capture_aspect` | the encoder format |
| `virtual_display_width`, `virtual_display_height` | the virtual display actually created |
| `capture_tuning.source` | `control-channel` or `build-default` |
| `capture_tuning.requested_*` / `effective_*` | what the host asked for, and what happened |
| `capture_tuning.clamps` | one line per value that was not honoured |
| `geometry_notes` | why the geometry is what it is, when something moved it |

The three geometries are separate on purpose. Nobody has established which API
the reshaped surface reaches, and a run where they disagree is the evidence
that settles it.

### ATTENDED CHARACTERIZATION CHECKLIST

Run this donned, with a second person able to read host output, after
deploying the matched APK and host server pair (the protocol version changed;
see *Protocol compatibility*). Record the Horizon OS version. ADB is needed
only for arming and logs; the recording itself is driven over the control
channel.

Per run, always the same five steps:

1. **Arm.** `tools/hypxrrecorder-filming-mode <preset>` and read back what it
   printed. If a property did not take, stop: nothing after this proves
   anything.
2. **Record.** `wivrnctl recorder start [options]`, accept the visible Horizon
   consent prompt, then stay donned for about 20 seconds. Move your head, put
   a hand through passthrough, and keep at least two HypXRland monitors in
   view with something animating on one of them. A still capture cannot show
   judder, stale pixels, or a frozen mirror.
3. **Stop.** `wivrnctl recorder stop`, and note the reported `.mp4` path.
4. **Pull.** `wivrnctl recorder pull --latest --out ~/Videos/filming-mode`.
5. **Read.** The sidecar, and frames:

```sh
jq '{source_width, source_height, source_aspect, display_mode_width,
     display_mode_height, window_metrics_width, window_metrics_height,
     width, height, measured_fps, maximum_sample_gap_ms,
     capture_tuning, geometry_notes}' <recording>.json
ffprobe -v error -select_streams v:0 \
    -show_entries stream=width,height,avg_frame_rate,bit_rate <recording>.mp4
ffmpeg -i <recording>.mp4 -vf 'select=eq(n\,150)' -vframes 1 frame.png
```

The runs, and what each outcome proves:

| # | Run | Command | Observation | Conclusion |
|---|---|---|---|---|
| 1 | baseline | `filming-mode off`, `recorder start` | `source_*` is 500x800 (or whatever this Horizon build hands out), one eye, passthrough included | The unarmed shape, and the control for every row below. Note it: every later row is read against this. |
| 2 | hd | `filming-mode hd`, `recorder start` | `source_*` becomes 1920x1920 | MediaProjection's mirrored display **is** reshaped by `capture.width`/`capture.height`. Filming mode works; go to row 4. |
| 3 | hd | as row 2 | `source_*` unchanged from row 1, and `display_mode_*` and `window_metrics_*` unchanged too | The capture properties do **not** reach the MediaProjection path; they only configure Meta's built-in recorder. Filming mode cannot be had this way -- the remaining options are Meta's own recorder, or a wearer-view render on the HypXRland side. |
| 3a | hd | as row 2 | `source_*` unchanged, but `display_mode_*` or `window_metrics_*` **did** change | The reshaped surface exists, and the recorder is reading its size from the wrong API. Fix: size the virtual display from whichever of the three moved, then repeat row 2. This is the outcome the three separate geometries in the sidecar exist to catch. |
| 4 | stereo | `filming-mode stereo`, `recorder start --width 3840` | `source_*` is 3840x1920, `source_aspect` 2.0, and the extracted frame shows two eye views side by side | `screenCaptureEye 2` is honoured on this path: stereo filming is available. `width`/`height` should equal 3840x1920, and `geometry_notes` should be empty. |
| 5 | stereo | as row 4 | `source_*` is 3840x1920 but the frame shows one eye stretched or duplicated | Geometry is honoured, eye selection is not. Record a 2:1 mono capture, or crop; do not label the file stereo. |
| 6 | stereo | as row 4 | `source_*` is 3840x1920 but `width`/`height` is smaller, with a `geometry_notes` entry | The encoder refused the full size. The note names the size it accepted; this is a hardware limit, not a filming-mode failure. |
| 7 | clamps | `filming-mode off`, `recorder start --width 7680 --fps 120 --bitrate 200000000` | `capture_tuning.clamps` lists all three, `effective_*` is 3840/72/40000000, and `logcat -s HypxrRecorder` shows one warning per clamp | The runtime settings path works end to end and the guarded bounds hold. This row needs no arming and no headset motion; it is the cheapest confirmation that the wire change is live. |
| 8 | cadence | `recorder start --fps 60` after the best row above | `measured_fps` in the sidecar approaches 60 | The cadence request reaches MediaCodec. If it stays near 30 while `effective_fps` is 60, the *source* is the limiter -- retry with `filming-mode <preset> --full-rate 1`. |

**Judder, every run.** This is the observation that decides whether a preset
is usable, and only the wearer can make it. While recording:

- the wearer reports whether the world judders, and whether HypXRland monitors
  keep updating;
- afterwards, `measured_fps` and `maximum_sample_gap_ms` in the sidecar say
  whether the encoder kept up, and `virtual_display_pauses` says whether the
  mirror was suspended;
- the HypXRland stereo invariants listed under the consent-focus row of the
  truth matrix must hold throughout: two eye quads, each `imageRect` covering
  exactly one half-width SBS pane, monitor damage still advancing.

A preset that produces a beautiful file and a juddering wearer is a failed
preset. Say so in the result, with the wearer's words.

**If arming appears to do nothing.** Before concluding row 3, try once more
with the WiVRn client restarted after arming: whether the capture surface is
sized when the capture starts or when the application starts is exactly the
kind of assumption this run exists to settle. Arm, exit the immersive session,
reconnect, then record.

**Rollback.** `tools/hypxrrecorder-filming-mode off` -- and a headset reboot
clears the properties anyway. Nothing here persists.

## Device-side take: passthrough cameras and raw microphone

Everything above records the *streamed, composited, re-encoded* view: whatever
Meta's compositor hands a MediaProjection virtual display. Every fidelity
ceiling in that path — the WiVRn stream's bitrate, the network during the take,
a second encode of an already-encoded picture, mono, no audio — is baked in at
capture time.

The device-side take records the headset's *own* sources instead, at their own
origins, each stamped onto one timeline, and leaves composition to a host that
has disk and time to burn. It is the device half of the architecture in
HypXRland's `docs/openxr/research/27-full-fidelity-capture.md`; the host half
(the composited-with-alpha overlay tap, the application audio, the pose
telemetry) is a separate piece of work on the HypXRland side. The two tiers
coexist: the MediaProjection recorder is still the instant-preview tier, a take
is the filming tier, and neither one's start or stop touches the other.

### Verbs

```sh
wivrnctl take-device start --cameras --mic [--camera-size 1280x960]
# The first take ever asks for the headset camera permission, in the headset.
wivrnctl take-device status
wivrnctl take-device stop
wivrnctl recorder list          # the take's files, alongside any recordings
wivrnctl recorder pull cameras/hypxrtake-<id>-camL.mp4 --out ~/Videos/take
```

A take must be asked for at least one source; `start` with neither `--cameras`
nor `--mic` is refused rather than producing an empty bundle that looks like a
success. `--camera-size` needs both axes.

### What a take writes

All of it lands in the recorder output directory
(`Android/data/<applicationId>/files/Movies/HypXRRecorder`), so the existing
`recorder list` and `recorder pull` machinery transfers it unchanged. Every
file is written to a `.partial` name and renamed when it is finished, which is
the same signal the recorder already uses for "still being written, do not pull
this".

| File | Contents |
|---|---|
| `cameras/hypxrtake-<id>-camL.mp4` | left passthrough camera, H.264, at the granted size |
| `cameras/hypxrtake-<id>-camR.mp4` | right passthrough camera |
| `hypxrtake-<id>-cameras.jsonl` | header line, then one line per captured frame per camera |
| `hypxrtake-<id>-mic.wav` | raw microphone PCM, 16-bit interleaved |
| `hypxrtake-<id>-mic.json` | its sidecar |

`<id>` is `YYYYMMDD-HHMMSS-mmm[-N]`, shared by every file of the take. (`start`
and `status` print the whole stem, `hypxrtake-<id>`, which is what to paste into
a `pull`.) The
transfer whitelist in `common/hypxr_recording_name.h` was extended to exactly
these names — `cameras/` is a fixed literal prefix accepted on the two camera
videos and nowhere else, so it grants no path traversal that was not there
before. `wivrnctl recorder pull --latest` deliberately ignores take files: a
take is several files that belong together and "the latest one" is not
something anybody means by it.

The camera record's first line is the header:

```json
{"record":"hypxrtake-cameras","record_version":1,"take":"hypxrtake-…",
 "intrinsics":{"L":{"camera_id":"…","fx":…,"fy":…,"cx":…,"cy":…,"skew":…,
                    "intrinsics":[…],"distortion":[…],"distortion_model":"…",
                    "pre_correction_active_array":[…],"active_array":[…],
                    "requested_size":[…],"effective_size":[…],"notes":[…]},"R":{…}},
 "extrinsics_head_to_camera":{"L":{"pos":[x,y,z],"quat":[x,y,z,w],
                                   "quat_order":"xyzw","axes":"openxr",
                                   "reference":"…","reference_frame":"head|null"},"R":{…}},
 "axes":"openxr",
 "extrinsics_android_raw":{"L":{"lens_pose_translation":[…],"lens_pose_rotation":[…],
                                "axes":"android_sensor","lens_pose_reference":"…"},"R":{…}},
 "timestamp_source":"REALTIME|UNKNOWN|unavailable",
 "t_device_ns_domain":"CLOCK_BOOTTIME|CLOCK_MONOTONIC",
 "clock_anchor":{"xr_time_ns":…,"monotonic_ns":…,"boottime_ns":…,"valid":true},
 "t_xr_ns_available":true,"video_pts_equals_t_device_ns":false,
 "frame_rate":30,"video_mime":"video/avc","os_version":"…",
 "horizon_os_version":"…","notes":[…]}
```

and every later line is one captured frame, in capture order:

```json
{"cam":"L","t_device_ns":123456789012345,"exposure_ns":4000000,"frame":7,"capture":7,"pts_us":…,"t_xr_ns":…}
{"cam":"L","t_device_ns":123456789045678,"exposure_ns":4000000,"dropped":true,"capture":8}
```

A field the camera did not publish is written as JSON `null`, never as a
plausible substitute. The header is rewritten when the take stops, so notes that
only exist afterwards — a camera that dropped out, an encoder that produced
nothing — are in the header a reader looks at first.

### How a line joins to a video frame

This is the contract, and it is the same ordinal rule the host side uses:

> **The n-th record for a camera that does not carry `"dropped": true` is the
> n-th frame of that camera's video.** Its `t_device_ns` is the authoritative
> time. The container's presentation timestamp is recorded beside it as
> `pts_us`, as evidence, and is never the join key.

It has to be a rule rather than an observation, because two things break the
obvious readings:

- **PTS is not the sensor timestamp.** Android compensates the timebase of
  buffers that go straight from a `REALTIME` camera into a video encoder, so the
  two need not even be on the same clock. What they share is a *constant*
  offset; the take measures it from its first paired frame and records it as
  `video_pts_offset_ns`, which is also how it detects a dropped frame.
- **A capture is not a video frame.** Buffers travel from the camera to the
  encoder's input surface through a queue, and an encoder that falls behind
  simply does not consume some of them. Those frames are captured, timestamped,
  and never encoded.

So records are written when a frame comes out of the *encoder*, not when it was
captured, and a capture that never got there is emitted **in place** — in
capture order, with its sensor time, marked `"dropped": true` and carrying no
`"frame"`. Anything still queued when the take stops is emitted the same way. A
frame that reached the video without a capture result keeps its ordinal and is
marked `"unmatched": true`, because leaving it out would shift every later frame
by one.

The header states the rule (`frame_alignment`, `frame_alignment_rule`) and
carries `frame_counts` per camera — captured, encoded, dropped, unmatched — so
a reader can check the arithmetic before trusting a take. The pairing itself is
a pure class with tests covering dropped frames, a rebased timebase, a take that
ends mid-flight, and jitter within half a frame interval.

### The axes question, and why the raw numbers are kept too

`extrinsics_head_to_camera` is in **OpenXR conventions** — right-handed, +X
right, +Y up, **−Z forward**, quaternion ordered `(x, y, z, w)` — because that
is what the offline compositor works in. Camera2 is not, and handing over
Android's numbers under an OpenXR name would produce a composite that is wrong
by a half-turn and looks nearly right, which is the worst kind of wrong.

What Android gives, and what the take does with it:

- `LENS_POSE_TRANSLATION` is the lens optical centre in metres in the frame
  `LENS_POSE_REFERENCE` names, which is right-handed with +X right, +Y up, +Z
  toward the viewer — the same axis directions OpenXR uses. It passes through
  unchanged: no z-flip, no reordering.
- `LENS_POSE_ROTATION` is defined by AOSP as the rotation that maps a point
  **from** the reference frame **into** the camera-aligned frame, `p' = R(q)·p`,
  where that frame's +Z runs along the optical axis and its +Y runs down the
  image. A head→camera *pose* is the opposite direction — the camera's
  orientation written in the head frame — so it is `R(q)ᵀ`, the quaternion
  conjugate. Then OpenXR's camera looks down −Z with +Y up, a half-turn about
  the shared X axis from Android's. Both steps together:

  ```
  q_head_to_camera = conjugate(q_android) ⊗ Rx(180°)
  ```

  with `Rx(180°)` the quaternion `(x,y,z,w) = (1,0,0,0)`. The result is
  canonicalised to `w ≥ 0` (q and −q are the same rotation) so that two takes
  of the same headset carry the same bytes.

#### `LENS_POSE_REFERENCE` is `GYROSCOPE`, and that means the head

The first attended take measured `GYROSCOPE`, and the constant's name is
misleading: **no IMU frame is involved on Horizon OS.** Meta's own shipping
sample — MRUK's `PassthroughCameraAccess` — composes exactly these numbers onto
the head node, and Meta's native documentation describes the pose as "relative
to the center of the HMD". So the origin is the head / centre-eye frame, which
is the origin OpenXR's `VIEW` space uses, and **no IMU-to-head offset belongs
anywhere in the pipeline.** The header says so directly: `reference` carries
Android's constant verbatim and `reference_frame` carries the reading of it
(`"head"` for `GYROSCOPE`, `null` for anything this take has never seen), so a
compositor can act on the second without having to know this story.

#### The conjugate was missing, and what that cost

The conversion shipped as `R(q) · Rx(180°)` — `(x,y,z,w) → (w,z,−y,−x)` — with
no conjugate. That is the inverse rotation composed with the right half-turn,
and it **mirrors the camera's pitch about the horizon**: a Quest 3's passthrough
cameras cant *downward* by about 10.9°, and the broken conversion stored them
canting upward by the same amount. A plausible magnitude with the wrong sign is
precisely the class of error that survives review and dies in front of an
audience.

Every take also records the untouched Camera2 arrays under
`extrinsics_android_raw`, tagged `"axes":"android_sensor"`, and that field is
what paid for itself here: the takes filmed with the mirrored conversion can be
repaired from their own files instead of being refilmed. Nothing may ever
normalise or "fix" those arrays.

The conversion is a pure class with tests that check what it does to vectors —
an unrotated camera ends up facing where OpenXR's forward points, a yaw of the
reference frame is the opposite yaw of the camera, the quaternion stays
unit-norm and canonical, and a known rotation round-trips. It is also pinned to
the real `LENS_POSE_ROTATION` values from the attended take, with an explicit
test that both cameras come out pointing **down**, and another that names the
missing-conjugate form and shows it pointing up. Those are the tests that would
have caught it.

### The clock question, and how it is answered

This is the load-bearing part, and it is the one Meta does not document at all.

Three clocks are in play:

- **XrTime** is what the WiVRn client stamps every packet it streams with. The
  client derives it from `CLOCK_MONOTONIC` through
  `xrConvertTimespecTimeToTimeKHR` (`client/xr/instance.cpp`), which is a
  runtime call, not promised to be the identity. It is also the timeline the
  host's own recorded poses live on, because the server's spaces are derived
  from exactly those packets.
- **`CLOCK_MONOTONIC`** is what Camera2 sensor timestamps use when
  `SENSOR_INFO_TIMESTAMP_SOURCE` is `UNKNOWN`.
- **`CLOCK_BOOTTIME`** is what they use when it is `REALTIME`. The two differ by
  however long the device has been suspended, which on a headset that gets
  doffed is not a rounding error.

Android is explicit about the mapping — "For camera devices implement UNKNOWN,
the camera framework expects that the timestamp source to be
`SYSTEM_TIME_MONOTONIC`. For camera devices implement REALTIME, … 
`SYSTEM_TIME_BOOTTIME`"
([AOSP `metadata_definitions.xml`](https://android.googlesource.com/platform/system/media/+/refs/heads/main/camera/docs/metadata_definitions.xml))
— but **nothing published says which one a Quest 3 passthrough camera reports.**
Neither of Meta's samples reads the key.

So the take does not guess. The client samples all three clocks back to back on
the network thread on its way to the take (`sample_clocks` in
`client/scenes/stream_network.cpp`), the take records that anchor and the
camera's declared `SENSOR_INFO_TIMESTAMP_SOURCE`, and every frame line carries
the raw `t_device_ns` **and** the mapped `t_xr_ns`. If the mapping later turns
out to need a correction, old takes can be re-derived from the raw numbers
instead of being thrown away.

Two consequences worth knowing before reading a take:

- The microphone track needs no conversion at all. It is a tee of the client's
  own microphone callback, so it is stamped with XrTime directly; that is what
  `"t_device_ns_domain":"xr_time"` in `-mic.json` means.
- The **video's** presentation timestamps are not always the sensor timestamps.
  Android documents that it compensates the timebase when buffers go straight
  from a `REALTIME` camera into a video encoder, which is exactly the path a
  take uses. That is why the join is ordinal and `pts_us` is only ever evidence
  — see *How a line joins to a video frame* above.

### Meta Passthrough Camera Access: what is documented, and what is not

Documented, and relied on:

- PCA arrived in **Horizon OS v74** and exposes **both** forward RGB cameras
  through standard Camera2. Meta's own Camera2 sample page says the raw Camera2
  path needs **v76+**, so treat v76 as the floor for this take.
  ([overview](https://developers.meta.com/horizon/documentation/native/android/pca-native-overview/),
  [Camera2 docs](https://developers.meta.com/horizon/documentation/native/android/pca-native-documentation/),
  [samples](https://developers.meta.com/horizon/documentation/android-apps/passthrough-camera-samples/))
- **Passthrough must be enabled** for the API to work at all
  ([overview](https://developers.meta.com/horizon/documentation/native/android/pca-native-overview/)).
  HypXRland runs an alpha-blend session, so this holds in normal use — but a
  take started outside one will find nothing.
- Two vendor metadata keys identify the cameras:
  `com.meta.extra_metadata.camera_source` (always `0` for passthrough RGB) and
  `com.meta.extra_metadata.position` (`0` leftmost, `1` rightmost, *from the
  perspective of someone wearing the headset*)
  ([overview](https://developers.meta.com/horizon/documentation/native/android/pca-native-overview/)).
  Meta's own samples disagree about the element type — the Kotlin ones construct
  `Key(name, Int::class.java)`, the Unity one reads a one-element byte array —
  so the take looks the tag up among `CameraCharacteristics.getKeys()` by name
  and accepts a `Number`, a `byte[1]` or an `int[1]`. The question never has to
  be answered.
- Sizes are **enumerated, never assumed**. Meta says outright "do not simply
  select the largest available resolution from the supported configurations".
  1280×960 exists on every release with the API; v83 adds 1280×1280 and several
  others, with a taller — still not full — field of view.
- The performance block Meta publishes today reads 60 Hz, 20–40 ms latency,
  1280×1280 max, ~45 MB and 1–2 % GPU per streamed camera. The 30 Hz / 40–60 ms
  / 1280×960 figures this project was designed against were the v74-era text and
  were edited out at v83 ([overview](https://developers.meta.com/horizon/documentation/native/android/pca-native-overview/);
  [v74-era snapshot](https://web.archive.org/web/20251010210149/https://developers.meta.com/horizon/documentation/native/android/pca-native-overview/)).
  The take's default is still 1280×960 at 30 fps, because the budget question is
  not what the camera can produce but what an XR2 can encode twice over while it
  is decoding and compositing the WiVRn stream.
- Intrinsics are real. Meta's Unity sample and its Spatial Scanner showcase both
  read `LENS_INTRINSIC_CALIBRATION` and pair it with
  `SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE` — the pre-correction array, not
  the plain active array — and the Scanner throws if either is null
  ([Unity sample @ `90251538d`](https://github.com/oculus-samples/Unity-PassthroughCameraApiSamples),
  [Spatial SDK samples](https://github.com/meta-quest/Meta-Spatial-SDK-Samples)).
  Element order is AOSP's `[f_x, f_y, c_x, c_y, s]`, in pixels of that array, so
  a take at a smaller size needs them scaled — which is why the take records both
  rectangles.
- Extrinsics are real too: "the camera configuration information includes the
  lens position and rotation relative to the center of the HMD"
  ([Camera2 docs](https://developers.meta.com/horizon/documentation/native/android/pca-native-documentation/)),
  and Meta's samples compose `LENS_POSE_TRANSLATION` / `LENS_POSE_ROTATION` with
  the head node pose. AOSP fixes the units: translation in metres, rotation as a
  quaternion in `(x, y, z, w)` order.
- The permission is a standard runtime permission, "same as original
  `android.permission.CAMERA`"
  ([Camera2 docs](https://developers.meta.com/horizon/documentation/native/android/pca-native-documentation/)).
  Meta's two pages contradict each other about whether plain
  `android.permission.CAMERA` is *also* required — the Camera2 page says both,
  the overview page says either — so the manifest declares both, the take asks
  for both in one request, and either grant is treated as permission to try.

Not documented, and therefore recorded rather than assumed: which
`SENSOR_INFO_TIMESTAMP_SOURCE` a Quest reports, which `LENS_POSE_REFERENCE` it
reports (AOSP's enum has no "centre of the HMD" value; if it says `GYROSCOPE`
the origin is the IMU, which is not the OpenXR VIEW origin), whether
`LENS_DISTORTION` is populated at all, and whether a `MediaCodec` input surface
is even an acceptable Camera2 output target on Horizon OS. That last one is the
schedule risk: Meta's own streaming showcase serves software MJPEG rather than
using a hardware encoder, which is weak circumstantial evidence and no more. If
the surface is refused, the take says so in the camera's notes —
"the camera refused a MediaCodec input surface … an ImageReader path would be
needed on this OS" — and still writes its header, its microphone track and its
frame timing, so the run is not wasted. The remedy is an
`ImageReader(YUV_420_888)` path feeding `MediaCodec` ByteBuffer inputs, which
Meta's samples demonstrate is available; it is not implemented, because a
second, untestable encode path written on speculation is worse than one
attended run that settles the question.

Also worth knowing before an attended run: after the first install of an app
using the camera API on a freshly flashed v74, Meta documents that the RGB
channels can come up flipped until the device is rebooted.

### How it is built, and what it deliberately does not do

- **The cameras run in the recorder process**, not the immersive one, behind the
  same private content-provider control surface the recorder already uses. Each
  camera writes into a `MediaCodec` input surface and each codec drains on its
  own thread. Nothing in the take can reach the frame loop.
- **The microphone is a tee, not a second capture.** The client opens its AAudio
  input stream in `EXCLUSIVE` sharing mode whenever the server negotiates a
  microphone, and a second input stream in the same process is exactly the
  contention this tree already carries a silence watchdog to survive. The tee
  costs one relaxed atomic load per audio callback, takes the queue lock with
  `try_lock` and drops a block rather than ever waiting, and counts what it
  dropped into `frames_dropped`.
  **The consequence is a real limit**: `--mic` records only what WiVRn is
  already capturing, so a session with the microphone off produces a mic sidecar
  that says "no microphone PCM arrived: the WiVRn microphone is not streaming in
  this session" and an empty WAV. Opening an independent `AudioRecord` when the
  client has no microphone stream at all would close that gap and is the obvious
  next step; it was not written on speculation, because the failure mode it
  risks is wedging the microphone the voice daemon depends on.
- **WAV, not FLAC.** The track is meant to be raw device PCM. There is no FLAC
  encoder reachable from the client process without pulling in a codec library
  or bouncing the audio through `MediaCodec` in another process, and AAC in an
  `.m4a` would have made the "raw PCM" claim false. `ffmpeg -i take-mic.wav
  take-mic.flac` is a one-line step on a host that is about to run an offline
  compositor anyway.
- **H.264, 10 Mbit/s, 30 fps per camera by default**, overridable at build time
  with `-Phypxr_take_camera_{width,height,frame_rate,bit_rate}`. Two encoders on
  an XR2 that is simultaneously decoding the WiVRn stream is the budget, and it
  is the wearer who pays for a wrong guess.
- **A take with no cameras still writes its header.** The clock anchor and the
  take's identity are what the microphone track and the offline compositor both
  need, and a take nobody can place in time is not worth having.
- **`rolling_shutter_skew_ns` is recorded and unused.** Rolling-shutter
  correction is a v2 compositor concern, and it is impossible without the
  sensor's readout time — which is a capture *result* on Android, not a
  characteristic, so it is taken from the first frame that carries one. Costing
  nothing to record and being unrecoverable afterwards is the whole argument.
- **There is deliberately no device-side pose track.** An IMU-rate head pose
  track is what rolling-shutter correction eventually needs, and it already
  exists: the client's tracking thread locates the head several times per
  display frame and streams every sample to the host as
  `from_headset::tracking`, stamped in the same XrTime the take uses. Recording
  it a second time on the headset would duplicate data the host already has,
  add a third writer to a process that is encoding two video streams, and
  create two versions of the same track that could disagree. It belongs in the
  host half of the bundle, at the rate the client already sends.

### ATTENDED CHECKLIST: device-side take

Run donned, with a second person reading host output, after deploying the
matched APK and host server pair — the protocol version changed again (see
*Protocol compatibility*). Record the Horizon OS version, and note that PCA
needs v74 (v76 for the raw Camera2 path this take uses) and passthrough enabled.

| # | Step | Command | Expected | What a failure means |
|---|---|---|---|---|
| 1 | Grant | `wivrnctl take-device start --cameras --mic` | `take-device status` reports `requesting_consent`; the wearer sees Horizon's camera permission dialog and accepts; status then moves to `recording` | If no dialog appears and the detail names `v74`, this OS has no PCA — stop. If it appears and status stays `requesting_consent`, the permission Activity is not routing its result. |
| 2 | Second take | run step 1 again after a `stop` | no dialog at all; straight to `recording` | The grant is permanent; a second prompt means the permission is being re-requested, which would interrupt the session on every take. |
| 3 | Short take | wearer stays donned ~30 s, moves head, waves a hand through passthrough, keeps two HypXRland monitors in view with something animating, and **speaks** | — | A still take cannot show judder, rolling shutter, or a dead microphone. |
| 4 | Stop | `wivrnctl take-device stop` | detail names the camera count, the elapsed time and the microphone frame count | A stop that reports zero microphone frames means the WiVRn microphone was not streaming (see the limit above), not that the tee is broken. |
| 5 | Pull | `wivrnctl recorder list`, then `recorder pull` each of the five names into `~/Videos/take` | all five transfer, each with a matching digest | `cameras/…` refused means the whitelist extension did not deploy — the APK and the server are not a matched pair. |
| 6 | Timestamps monotone | `jq -c 'select(.cam=="L") \| .t_device_ns' hypxrtake-*-cameras.jsonl \| sort -c -n && echo monotone` | prints `monotone`; same for `R` | Out-of-order sensor timestamps would break every downstream reprojection. |
| 6a | Ordinal rule holds | count `select(.cam=="L" and (.dropped\|not))` lines against `ffprobe -count_frames` on `camL.mp4`, and check `.frame_counts` in the header adds up | the two counts are equal, and `captured = encoded + dropped` | This is the join the whole offline composite rests on. If the counts disagree, do not compose from this take until the disagreement is explained. |
| 7 | Cadence | count lines per camera and divide by the take's length | close to the requested 30 fps | Well below it: the camera did not sustain the rate under encode load. Note the number; it is the budget answer. |
| 8 | Intrinsics present | `jq '.intrinsics.L \| {fx,fy,cx,cy,distortion,pre_correction_active_array}' <first line>` | `fx`/`fy`/`cx`/`cy` non-null, array rectangle present | `null` intrinsics mean the offline compositor cannot project this take; record it, it is a documented unknown. |
| 9 | Extrinsics and reference | `jq '.extrinsics_head_to_camera, .timestamp_source, .t_device_ns_domain'` | `pos`/`quat` non-null, and **write down `reference` and `timestamp_source`** | These two values are the entire clock/pose contract and nobody has published them for a Quest. This row is the point of the run. |
| 9a | Extrinsics sanity | with the headset still, point a camera at a target whose position in the room is known; project it through `intrinsics` + `extrinsics_head_to_camera` and the head pose at that frame's `t_xr_ns` | the projection lands on the target | This is the only check that can catch a wrong axis convention. It has already caught one: the conversion shipped without conjugating Android's quaternion, which mirrored both cameras' pitch. Both should now cant *down* about 10.9°; a stored *up* pitch means the fix is not in this build. If it fails, `extrinsics_android_raw` has the untouched numbers to re-derive from. |
| 9b | Readout time | `jq '.intrinsics.L.rolling_shutter_skew_ns'` | a positive number, or `-1` with a note | Not used by v1. Unrecoverable afterwards, which is why it is recorded now. |
| 10 | Clock sanity | compare `clock_anchor.boottime_ns - clock_anchor.monotonic_ns` against the headset's uptime-minus-awake | a plausible suspend gap | A gap of zero on a headset that has slept means one of the readings is not the clock it claims to be. |
| 11 | PTS offset measured | `jq '.video_pts_offset_ns, .video_pts_equals_t_device_ns' <first line>` | an offset of 0 for a `CLOCK_MONOTONIC` camera, and a large constant one for a `REALTIME` camera | This is the number that says whether Android rebased the encoder's timebase, which nobody has published for a Quest. Either answer is fine — the join is ordinal — but write it down. |
| 11a | Dropped frames | `jq -c 'select(.dropped)' hypxrtake-*-cameras.jsonl \| wc -l` | ideally 0; whatever it is, it is the encoder's real headroom at this size | A nonzero count is not corruption — those frames are marked and skipped — but it is the budget number for row 13. |
| 12 | Mic audible | play `hypxrtake-<id>-mic.wav`; `jq . hypxrtake-<id>-mic.json` | the wearer's voice is audible; `frames_dropped` is 0 and `sample_rate_hz`/`channels` match the session | Nonzero `frames_dropped` means the writer could not keep up with the audio callback — note the count, it is a real-time budget number. |
| 13 | Judder | the wearer says, during step 3, whether the world judders and whether HypXRland monitors keep updating; afterwards check the stereo invariants from the truth matrix | no judder, monitors keep updating, two eye quads with correct `imageRect` halves | **A take that produces beautiful files and a juddering wearer is a failed take.** Say so in the result, in the wearer's words, and retry with `--camera-size 640x480` before concluding the feature is unusable. |
| 14 | Thermals | note the headset's temperature and any Horizon thermal warning after two consecutive 5-minute takes; repeat step 13's judder question on the second one | no thermal notice, judder unchanged | Meta publishes no thermal figures for PCA. Two encoders plus a decode is the heaviest thing this client has ever asked of the XR2, and a take that is fine for 30 s and not for 5 minutes is the outcome that decides whether takes are a filming tier or a clip tier. |
| 15 | Doff | doff mid-take, wait, don again, then stop | the take survives, or its notes say the camera disconnected | Undocumented behaviour. Whatever happens is a finding. |
| 16 | Concurrency | run `recorder start` (the MediaProjection tier) during a take | both run; both files land | They are separate lifecycles by construction; if one stops the other, that is a bug in this change. |

**Rollback.** Reinstall the previous APK and restore the paired host server —
the protocol version changed, so they move together. Nothing a take writes
persists anywhere but the recorder output directory.

## Quest 3 truth matrix

None of the following are established by host tests or a successful APK build.
Test every row on the target Quest 3 and record the Horizon OS version.

| Question | Procedure | Pass evidence |
|---|---|---|
| Passthrough/world | Record while moving a hand/object through passthrough | Non-black, changing world pixels registered to XR content |
| HypXRland | Move and overlap at least two virtual monitors | Monitors present with stable placement and correct overlap |
| hypxrhud | Show HUD above both game and monitors | HUD present in expected z-order |
| Guardian | Approach and cross the configured boundary | Record whether boundary/system warning is included |
| Horizon system UI | Open Quick Settings while recording | Record which system layers are included/redacted |
| Eye/crop/FOV | Use asymmetric per-eye markers and edge markers | Identify eye choice, crop, aspect ratio, and approximate FOV |
| Secure content | Display known protected video/UI | Protected pixels remain redacted; recording continues safely |
| Consent focus | Start during an active WiVRn stream | Correlate `HypxrRecorder` consent lifecycle, `[android-lifecycle] APP_CMD_*`, client `Session state changed`, and host WiVRn session/wear logs; confirm stereo and live frames recover before recording continues |
| Projection revoke | Revoke capture using Horizon UI | Clean `.mp4`, `projection-revoked` reason, WiVRn survives |
| 72/90/120 Hz | Repeat at each supported headset refresh rate | Sidecar cadence and duplication/drop behavior documented |
| Ten-minute stability | Record motion and audio-disabled stream for 10 minutes | Valid MP4, bounded stop, no XR/session loss or thermal failure |

For the consent-focus row, instrument and assert the HypXRland stereo contract
before opening consent, while focus is displaced, immediately after focus is
restored, and after stopping the recorder:

- `stereoProducer=depth` and `stereo=sbs` remain attached to the XR monitor;
- two eye quads are submitted;
- each quad's `XrSwapchainSubImage.imageRect` covers exactly one half-width SBS
  pane, never the full packed surface;
- monitor damage continues to advance after focus returns.

A capture showing both packed eye panes compressed into one logical monitor is
a failure even when tracking and passthrough continue. That symptom means the
raw SBS producer surface escaped the per-eye sub-image path; it is not a generic
Quest eye swap or binocular-display failure.

Also inspect whether the capture is an undistorted monoscopic casting view or a
lens/eye surface. A pass must not be described as an exact retinal capture
unless the recorded geometry demonstrates that.

## Known MVP limits

- AVC video only; audio is deliberately disabled.
- A recording stays on the headset until it is explicitly pulled.
- `pull` prints no progress while it runs. The size and the pacing are printed
  before the transfer starts, so the duration is predictable, but a long
  trickle is silent until it finishes.
- The host verifies the digest in the main loop, which blocks it for the time
  it takes to hash the file (well under a second per gigabyte). The driver
  process, which carries video, is not involved.
- The guarded requested encoder cadence is 30 fps at an aspect-preserving
  maximum width of 1920 pixels, unless a host asks for something else on the
  start command, in which case the headset's clamps apply. The sidecar's
  measured cadence is authoritative either way.
- Whether Meta's capture properties reshape the surface MediaProjection
  mirrors is unknown, and no host-side test can establish it. Until the
  characterization checklist has been run, treat filming mode as an
  experiment, not a feature.
- A process or device crash intentionally leaves `.mp4.partial`; it may not be
  playable because MP4 finalization did not complete.
- Desktop notifications and the clean host-compositor backend remain future
  phases.

## Attended validation: transfers

Nothing below is established by a host build. Run it against the headset after
deploying a matched APK and host server, and record the Horizon OS version.

| # | Step | Pass evidence |
|---|---|---|
| 1 | With no headset connected, `wivrnctl recorder list` and `wivrnctl recorder pull --latest` | Both fail with `no headset is connected`, nothing written |
| 2 | Connect the headset, stay out of an immersive app, `wivrnctl recorder list` | Lists the recordings already on the device with plausible sizes and timestamps |
| 3 | `recorder start`, accept consent, `recorder list` | The new capture appears as `in progress` with a `.mp4.partial` name |
| 4 | `wivrnctl recorder pull <that .partial name>` | Fails with `not a recording name`, nothing written |
| 5 | `recorder stop` | Prints `idle` and an `output:` path ending in `.mp4`, never `.partial` |
| 6 | `wivrnctl recorder pull --latest` while idle | Video and `.json` sidecar land in `~/Videos`, printed digest matches `sha256sum`, no `.part` file left, the file plays |
| 7 | Start an OpenXR app so video streams, then `wivrnctl recorder pull --latest --out /tmp/pulltest` | Refused with the streaming message; `/tmp/pulltest` has no partial file |
| 8 | Repeat step 7 with `--while-streaming` | Transfer completes at roughly 400 kB/s; wearer sees no judder; HypXRland monitors keep updating; digest matches |
| 9 | Start a full-rate pull while idle, then launch an OpenXR app mid-transfer | Server log shows `re-paced`, the transfer continues without restarting, digest matches |
| 10 | Disconnect the headset mid-transfer | `wivrnctl` fails with a disconnect error, a nonzero `.<name>.part` remains, and the recorder is not wedged: `recorder status` still answers |
| 11 | Reconnect and pull the same recording again | Server log shows a nonzero start offset, the transfer resumes, digest matches, file plays |
| 12 | Pull the same recording once more | Refused with `already exists`, the existing file is untouched |
| 13 | `wivrnctl recorder pull ../../etc/passwd` and `wivrnctl recorder pull /etc/passwd` | Both fail with `not a recording name`, nothing written or read |

For steps 8 and 9, watch the same HypXRland stereo invariants the consent-focus
row above requires: a throttled transfer must not change per-eye sub-image
submission or stall monitor damage.

## Integration and machine handoff (2026-08-14)

This section records the exact development state used for the current
HypXRland handoff. It is provenance for one machine, not a general installation
recipe.

The recorder implementation source of truth is branch
`hypxrrecorder-quest3` at commit
`1f4b5eda00cbb77f36234c99603645bdf0d65546`. That tree contains both the
Quest recorder implementation and the host protocol/control implementation.
The active HypXRland host must not be rebuilt directly from this tree: its
cross-GPU and Monado work lives on `/home/ajg/code/wivrn-xg`, branch
`xg-round-6`. The host-only recorder carrier is integrated there at
`4a6ba9f986c6b0e2f02826189694da1b26bfe2b6` without changing `patches/` or
`monado-rev`.

The deployed artifacts and SHA-256 digests are:

| Artifact | Path | SHA-256 |
|---|---|---|
| Recorder-enabled Quest APK | `/home/ajg/code/wivrn-wt-hypxrrecorder/build/outputs/apk/releaseDebuggable/wivrn-wt-hypxrrecorder-releaseDebuggable.apk` | `b34e4c0e6d417d3c32b3eaa7da8893d94ff6fa00df7089de7607061e174b4790` |
| Active host server | `/home/ajg/code/wivrn-xg/build-server/server/wivrn-server` | `f53ec9a15c136bb043f9ab3936cd515fc15585ad17a8b29a8b6de812237a2a14` |
| User-local CLI | `/home/ajg/.local/bin/wivrnctl` | `e6bbe0a19b62fd217239fcd8cc180a34446116d44fe807a1607f8cbd4c7f2fdb` |

The APK was built with:

```sh
env ANDROID_HOME=/home/ajg/Android/sdk \
    ./gradlew assembleReleaseDebuggable -Phypxr_recorder_probe=ON
```

It is signed by the local WiVRn test certificate whose SHA-256 certificate
digest is
`38da2001547643f923e2da6821811c133888b3b29ff03c4c777fb3da784dc108`.
The installed Quest APK was pulled and byte-verified against the digest in the
table. The host server and user-local CLI were rebuilt from the paired
`xg-round-6` carrier. The CLI path is written explicitly in validation commands
because it intentionally shadows `/usr/bin/wivrnctl` only when the user's
`PATH` includes `~/.local/bin`.

Rollback copies are preserved in:

```text
/home/ajg/.local/state/hypxrland/recorder-control-20260814-GPmD4a/
```

| Rollback artifact | SHA-256 |
|---|---|
| `wivrn-quest.before.apk` | `e8c9f14afb62d80759148c1eddbfcbcb34e1579156c22ecd983b159863fa5405` |
| `wivrn-server.before` | `af221f194fce7e6d9eed8d824807041efeb3d97cfbc934d3852f8de3afb9b22d` |
| `wivrnctl.before` | `3d8029e096c9884d1d38b82978eb060217f4ab7351f849e6adb2e21633e4da66` |

Rollback must restore the host server and CLI as a matched pair, reinstall
`wivrn-quest.before.apk`, and then restart only the user WiVRn service. Verify
all three hashes before restoring them. Do not replace a running server binary
or reinstall the APK during an active immersive session.

Host builds and packet round-trip tests passed, the recorder-enabled APK built,
and all 20 recorder JVM tests passed. The installed control path was verified
only through its expected disconnected failure:

```sh
/home/ajg/.local/bin/wivrnctl recorder status
# call to RecorderCommand failed: no headset is connected
```

Attended end-to-end validation is still pending. The next agent must connect
the headset, run `recorder start`, have the wearer accept the visible Horizon
capture prompt, poll `recorder status` until it reports `recording`, run
`recorder stop`, and verify the output on-device before describing the feature
as demonstrated. This validation must also execute the truth-matrix checks
above; a successful build, install, or disconnected-status error is not capture
evidence.

## Transfer feature status (2026-08-15)

`wivrnctl recorder list` and `wivrnctl recorder pull` are newer than the
deployment recorded above and are **not deployed**. The artifacts in that table
predate them and speak the older protocol.

Because the protocol version hash changed, a headset running the deployed APK
and a host running a build with transfers will refuse each other at the
handshake. Install the new APK and the new host server together, keeping the
rollback pair intact.

Two things about this machine's Android toolchain, learned the hard way:

- `toktx` is not on the default `PATH`. It lives in
  `/home/ajg/code/wivrn/.toolchain/ktx/bin`, and the client CMake requires it.
  Prepend that directory or the native build fails at configure time.
- The system JDK is 26, which Gradle 8.13 does not support well enough to even
  create the unit-test tasks (`Could not create task of type 'AndroidUnitTest'
  ... Type T not present`). `assembleReleaseDebuggable` configures and builds
  fine; only `test*UnitTest` is blocked. Run the JVM recorder tests under a JDK
  Gradle 8.13 supports, for example
  `./gradlew -Dorg.gradle.java.home=<jdk21> testReleaseDebuggableUnitTest`.
  The `.toolchain/jdk` beside `toktx` is a JDK 17 and serves for both. The
  recorder classes the tests touch are deliberately free of Android types, so
  they can also be compiled straight against `android.jar` and run with
  `org.junit.runner.JUnitCore` when Gradle is in the way; the JUnit 4 and
  Hamcrest jars Gradle already downloaded are enough.

## Capture tuning status (2026-08-16)

Filming mode, the runtime capture settings, and the reshaped-source handling
are newer than both sections above and are **not deployed**. They were built on
branch `hypxrrecorder-capture-tuning` for the attended characterization run and
have never spoken to a headset.

What host-side work does and does not establish here:

- Established: the packets round-trip, the clamps behave, the sidecar renders
  every field the checklist reads, the server and `wivrnctl` build and the new
  options parse, and the recorder-enabled APK builds.
- Not established: whether any `debug.oculus.*` property reaches the
  MediaProjection path, what the reshaped source looks like, whether the
  encoder accepts 3840x1920 on this XR2, and what any of it costs the wearer.
  Every one of those is a row in the characterization checklist.

The protocol version hash changed again (`0x593b34ecc1a02b60` to
`0x3b611d6105609e5c`), so this APK and this host server must be installed as a
pair, and neither speaks to the currently deployed counterpart.

## Device-side take status (2026-08-17)

The take is newer than everything above and is **not deployed**. It has never
spoken to a headset, and no passthrough camera has ever been opened by this
code.

What host-side and JVM work does establish:

- the packets round-trip, including the take's clock anchor, and the take verbs
  were appended so every command the deployed pair already speaks keeps its
  number;
- the transfer whitelist accepts exactly the five take names and still refuses
  everything it refused before, including a `cameras/` that is a symbolic link,
  a `cameras/` with a second component, and a camera video named without the
  prefix;
- all five files of a take pull back to back — the case that exposed the
  retire-before-send race;
- the clamps, the camera-side choice and its fallbacks, the size choice, the
  permission policy, the JSONL header and frame lines, the take's file naming
  and the WAV header are covered by tests, and the recorder assertions actually
  run now;
- the ordinal join is covered against a model that counts video frames
  independently: dropped frames, a rebased container timebase, a take that ends
  with frames still in flight, an encoded frame with no capture result, and a
  bounded backlog;
- the Android-to-OpenXR axis conversion is covered by what it does to vectors —
  an unrotated camera faces where OpenXR's forward points, a yaw stays a yaw,
  the quaternion stays unit-norm, and a known rotation round-trips;
- the server, `wivrnctl` and the recorder-enabled APK build, and the new
  options parse.

What only a headset can settle — in the order it would hurt to learn late:

1. **Whether a `MediaCodec` input surface is an acceptable Camera2 output on
   Horizon OS.** Undocumented. If it is not, a take records its header, its
   timing and its microphone but no video, and the remedy is an `ImageReader`
   path. Checklist row 5 and the camera notes.
2. **`SENSOR_INFO_TIMESTAMP_SOURCE` and `LENS_POSE_REFERENCE`.** These two
   values are the whole clock-and-pose contract for offline composition and
   nobody has published either for a Quest. Rows 9 and 10; write them down.
2a. **Whether the Android-to-OpenXR axis conversion is right.** Row 9a projects
   a known target through it. The conversion rests on two documented-but-
   unverified links, and a half-turn error is invisible until the footage is
   watched; `extrinsics_android_raw` is what makes a wrong answer recoverable.
3. **Whether the vendor position metadata reads back**, and if not, whether the
   lens-pose fallback puts L and R on the right sides. Row 8's notes say which
   path was taken.
4. **The judder and thermal budget** of two camera encodes on an XR2 that is
   also decoding and compositing the WiVRn stream. Rows 13 and 14. This is the
   one that decides whether a take is a filming tier or a clip tier.
5. **Whether `LENS_DISTORTION` is populated at all.** Row 8.
6. **Doff, system dialogs and passthrough being turned off** during a take.
   Row 15.

The branch has had one adversarial read for concurrency, path safety, state
holes and error-path leaks. It found a self-deadlock in the transfer worker
that would have hung the client on disconnect, a take stop that finished under
the same monitor its record writers needed, a microphone start that could race
its own stop into `std::terminate`, a drain loop that truncated frames still in
the encoder, note lists shared by four threads, a start that answered with the
running take's id, a service instance that could wedge the subsystem for the
life of the process, and a permission dialog that could leave a take waiting
forever. All are fixed; the transfer one has a regression test where a hang is
the failure.

Known limits that are not questions:

- `--mic` records only what WiVRn is already capturing. A session with the
  microphone disabled produces an empty WAV and a sidecar saying so. Closing
  that gap means an independent `AudioRecord`, deliberately not written.
- The microphone track is WAV, not FLAC.
- Video is H.264 at 10 Mbit/s per camera by default. HEVC would halve it; AVC
  is what every Quest encoder is known to accept.
- The host half of the full-fidelity bundle — the composited-with-alpha overlay
  tap, the application audio, the pose telemetry, `stage_correction` — is not
  here. A take is the device half of
  `docs/openxr/research/27-full-fidelity-capture.md` and composes with it, not
  instead of it.

The protocol version hash changed again (`0x3b611d6105609e5c` to
`0x31fb598ecb986230`), so this APK and this host server must be installed as a
pair, and neither speaks to the currently deployed counterpart.

## First attended run of the device-side take (2026-08-17)

The take ran on hardware for the first time. **Partial success with a decisive
failure signature**, and the failure is worth more than the success because it
is unambiguous.

### What worked

- The permission flow, end to end: `requesting_consent` → the wearer accepted
  Horizon's dialog → `granted`, and a second take asked for nothing.
- `openCamera()` succeeded on both cameras.
- **Every characteristic came back with real values.** This is the part that
  answers questions this doc had been carrying as unknowns:

| Question this doc asked | Measured on hardware |
|---|---|
| Are intrinsics populated at all? | **Yes.** fx ≈ 867.3, principal point ≈ (641, 638) |
| Which array are they in? | `SENSOR_INFO_ACTIVE_ARRAY_SIZE` 1280×1280 |
| `LENS_POSE_REFERENCE`? | **`GYROSCOPE`** — which on Horizon OS means the **head / centre-eye** frame, the same origin OpenXR's VIEW space uses. (This row first read "so the origin is the IMU"; that was a reading of the AOSP constant's name, and it is wrong. Meta's own MRUK sample composes these poses straight onto the head node and their native docs say "relative to the center of the HMD". No IMU offset is needed. See *The axes question* above.) |
| `SENSOR_INFO_TIMESTAMP_SOURCE`? | **`UNKNOWN`** — so sensor stamps are `CLOCK_MONOTONIC`, and the take's `t_xr_ns` mapping goes through the monotonic reading |
| Frame-rate ranges? | `[1, 30]` present |
| Is `LENS_DISTORTION` published? | **No** — null |
| Is `SENSOR_ROLLING_SHUTTER_SKEW` published? | **No** — `-1` |
- The microphone tee worked exactly as designed: a 76.8 s 48 kHz mono WAV,
  peak −2.1 dBFS, 91% non-zero samples, 192 frames dropped out of 3,685,248
  (4 ms). It transferred and joined into the host bundle.

**The silver lining, and it is a real one:** Camera2 characteristics are static
metadata and arrive *before* — and independently of — any frame delivery. So a
take harvests full calibration even on a run where the cameras never produce a
single frame. Every number in the table above came out of a run that recorded
no video at all. Calibration harvesting is therefore not gated on the capture
path working, and a failed take is still evidence.

### What failed

Both cameras, identically:

```text
"camera disconnected during the take"
"encoder produced no samples; the video was left as a .partial"
"0 frames captured, 0 encoded, 0 dropped before the encoder, 0 without a capture result"
```

Zero capture callbacks, then `onDisconnected`.

### Diagnosis: three live hypotheses, and what the docs do to each

An earlier draft of this section said the absence of `onConfigureFailed` proved
the MediaCodec input surface had been accepted. **That was wrong**, and the
error is worth recording. Android documents that `onDisconnected` "may be called
instead of `onOpened` if opening the camera fails"
([AOSP, `CameraDevice.StateCallback`](https://developer.android.com/reference/android/hardware/camera2/CameraDevice.StateCallback#onDisconnected(android.hardware.camera2.CameraDevice))).
If the open failed outright, the capture session was never attempted, so
`onConfigureFailed` could not have fired — its absence proves nothing. The first
run did not record whether `onOpened` ever fired, and without that the evidence
splits three ways.

Android also enumerates exactly three reasons for a disconnect: "a change in
security policy or permissions; the physical disconnection of a removable camera
device; or the camera being needed for a higher-priority camera API client"
(same page). "The app is in the background" is not among them, which constrains
every theory below.

**H1 — the capture process holds no session.** The take ran in
`:hypxrrecorder`, which has a foreground service and no `XrSession`, while the
session lived in the main process.

- *For:* Meta states that "Only a single foreground app can access camera data
  at any time" and that "Once an app is minimized or closed, camera data will no
  longer be provided"
  ([Meta help](https://www.meta.com/help/quest/511837681585017/)); Meta's Unity
  integration tears the camera down when the application is paused
  ([Unity PCA docs](https://developers.meta.com/horizon/documentation/unity/unity-pca-documentation/)).
  Every Meta sample opens the camera from an Activity in the main process, and
  none uses a `Service` or a second process
  ([native sample](https://github.com/meta-quest/Meta-Passthrough-Camera-API-Samples),
  [Unity sample](https://github.com/oculus-samples/Unity-PassthroughCameraApiSamples)).
- *Against, and this is decisive against the strong form:* Meta's own native
  sample is **a flat 2D Compose Activity with no OpenXR session at all**, and it
  works ([samples page](https://developers.meta.com/horizon/documentation/android-apps/passthrough-camera-samples/)).
  So an `XrSession` is provably not a precondition for frame delivery. Meta's
  restriction is phrased at *app* granularity and our app was foreground;
  Android's while-in-use accounting is per UID and package, not per process
  ([FGS restrictions](https://developer.android.com/develop/background-work/services/fgs/restrictions-bg-start));
  and a third-party project streams the passthrough cameras from a foreground
  service on Quest ([t-34400/camera-fgs](https://github.com/t-34400/camera-fgs)).
  What our helper process lacked that every working example has is **an
  Activity**, not a session.

**H2 — a MediaCodec input surface is not a legal capture target.** Meta
demonstrates `ImageReader` and `SurfaceTexture`/`TextureView` only, and publishes
no allow-list of output classes
([samples page](https://developers.meta.com/horizon/documentation/android-apps/passthrough-camera-samples/)).
Nothing in Meta's documentation says a `MediaCodec` surface works. This remains
untested, and the first run did not disprove it.

**H3 — only one passthrough camera may be open at a time.** We open both. Meta's
sample README limits an app to one camera while the docs describe both, a
contradiction that is open in Meta's tracker
([issue #41](https://github.com/oculus-samples/Unity-PassthroughCameraApiSamples/issues/41)).
Opening the second while the first was still being handed over is a plausible
way to lose both, which is what happened.

**Ruled out.** The size suspect is dead: 1280×960 is a first-class supported
resolution on every OS version that has the API, and Meta explicitly advises
picking a concrete tested resolution rather than the largest available
([Passthrough Camera](https://developers.meta.com/horizon/documentation/android-apps/passthrough-camera/)).
The permission is not it — it was granted and characteristics were readable.
Passthrough being off is not it — the session had it on throughout.

Worth checking against the headset's build: PCA is reported broken outright on
some Horizon builds
([issue #55](https://github.com/oculus-samples/Unity-PassthroughCameraApiSamples/issues/55)).

### Two documented answers that change the compositor's job

- **The frames are already rectified.** `LENS_DISTORTION` is null because Meta
  does not expose distortion parameters, and a Meta engineer states the images
  are undistorted: "the current Passthrough Camera images are undistorted
  images. Unfortunately the distortion parameters are not accessible."
  ([issue #24](https://github.com/oculus-samples/Unity-PassthroughCameraApiSamples/issues/24)).
  So the null is expected and benign, and the compositor needs no distortion
  model — a pinhole projection from the intrinsics is the right model.
- **The sensor clock is not contractually comparable to anything else.** With
  `SENSOR_INFO_TIMESTAMP_SOURCE` = `UNKNOWN`, Android says the timestamps
  "measure time since an unspecified starting point" and "are not guaranteed to
  be comparable to any other time source". The take's `t_xr_ns` mapping through
  the `CLOCK_MONOTONIC` anchor therefore relies on undocumented behaviour. It is
  very likely right on this device, and the take records the raw `t_device_ns`
  and the anchor separately precisely so that it can be re-derived if it is not.

### The change

Camera capture moves into the main process — the one with the Activity and the
session. This is **not** presented as a proven fix: H1's strong form is
disproven, and what the move actually buys is that the take now matches the
configuration Meta validates in every sample (camera opened from a process that
owns a foreground Activity) instead of the one Meta has never shown working.

It keeps its own foreground service so a take survives the app losing focus, and
the permission Activity moves with it because it answers into state that now
lives there. The control path loses a hop: `MainActivity` calls the take
controller directly rather than going through the recorder's content provider,
which would otherwise have driven a second, inert copy of the take's state in
the helper process. The MediaProjection recorder is untouched.

Render-loop safety, since the take is now a tenant of the process that renders:
setup — two encoders configured, two cameras opened — runs on the take's own
`HandlerThread`, not on the thread this process dispatches activity lifecycle
and input on. Every camera callback was already on its own thread.

**No wire change.** Moving capture between processes of the same APK touches no
packet: the protocol hash is `0x31fb598ecb986230`, unchanged, and identical to
the one in the attended run's `manifest.json`. This APK pairs with the server
that is already deployed.

Because one round cannot test three hypotheses by guessing, the rest of the
change is about making the next run *discriminating* rather than merely hopeful:

- **The camera state trace is recorded.** Every transition, in order, with
  whether `onOpened` had fired: `onDisconnected` before it means the open
  failed; after it means the camera was handed over and taken away. `onError`
  records the code by name — `ERROR_CAMERA_IN_USE` and
  `ERROR_MAX_CAMERAS_IN_USE` would settle H3 outright. `onConfigured` is
  recorded too, so "the surface was accepted" becomes a fact in the file rather
  than an inference from an absent callback.
- **The cameras are opened one at a time**, the second only once the first's
  fate is known. If H3 is real, this alone may fix it, and the trace says so.
- **`offered_sizes` and `capture_process`** are in the header, so the two
  suspects that could not be checked from the first take's files now can be.

### ATTENDED CHECKLIST: which of the three is it?

Deploy the paired APK. The protocol hash is unchanged, so the currently
deployed server already matches — verify rather than assume. Donned, in an
immersive session with passthrough on.

Row 2 is the whole run. Everything after it is either the celebration or the
bisection.

| # | Step | Expected | What it tells you |
|---|---|---|---|
| 1 | `wivrnctl take-device start --cameras --mic`, ~30 s with head motion and something animating in view, `stop` | status names two cameras and a microphone | — |
| 2 | `jq '.frame_counts' <first line of -cameras.jsonl>` | `captured` and `encoded` non-zero for L and R | **Non-zero: it was H1** — the process, and the take works. Skip to row 6. **Zero: read the trace in row 3**, which now says which of H2/H3 it is. |
| 3 | `jq -r '.intrinsics.L.notes[], .intrinsics.R.notes[]' <first line> \| grep '^state:'` | `onOpened` → `onConfigured` → frames | `onDisconnected` **without** `onOpened` ⇒ the open failed; the camera was never handed over, so H2 is not implicated and H3 or a policy denial is. `onDisconnected` **after** `onOpened` ⇒ handed over then taken; look at whether R's open is what killed L. `onError ERROR_CAMERA_IN_USE` or `ERROR_MAX_CAMERAS_IN_USE` on R ⇒ **H3 confirmed**, one camera at a time. `onConfigured` present with no frames ⇒ **H2 is the remaining suspect**: the surface was accepted and delivered nothing. |
| 4 | `jq '.capture_process' <first line>` | the main process, not `:hypxrrecorder` | If it still names the helper, the manifest change did not take — reinstall before drawing any conclusion. |
| 5 | If row 3 says H3: nothing to change — the opens are already sequenced. If it says H2: that is the next round's work (an `ImageReader` path feeding MediaCodec, which is the only target class Meta demonstrates) | — | Do not attempt it in the session; record and stop. |
| 6 | Play `cameras/…-camL.mp4` | passthrough video | An empty `.partial` with non-zero `captured` means the encoder, not the camera. |
| 7 | `jq -c 'select(.cam=="L" and (.dropped\|not))' …-cameras.jsonl \| wc -l` vs `ffprobe -count_frames` on camL.mp4 | equal | The ordinal rule the compositor rests on. |
| 8 | **Judder.** The wearer says, during row 1, whether the world judders and whether HypXRland monitors keep updating | no judder | Two camera encodes now share a process with the render loop. This decides whether the fix is usable, not just correct. Retry at `--camera-size 640x480` before concluding it is not. |
| 9 | Extrinsics sanity: point a camera at a target whose position is known, project it through `intrinsics` + `extrinsics_head_to_camera` and the head pose at that frame's `t_xr_ns` | lands on the target | `LENS_POSE_REFERENCE` is `GYROSCOPE`, which on Horizon OS is the head frame — the OpenXR VIEW origin — so **no** IMU offset is wanted; `reference_frame` in the header says `"head"` when that reading applies. The conversion's missing conjugate is fixed, so both cameras should now come out canting *down* about 10.9°: check the sign before anything else, because that is what was wrong. No distortion model — the frames are rectified. |
| 10 | `jq '.video_pts_offset_ns'` | 0, since the timestamp source is `UNKNOWN`/monotonic | A large constant would mean Android rebased anyway. |
| 11 | Doff mid-take, don again, stop | survives, or the trace says what happened | The foreground service exists for this. |
| 12 | Thermals: two consecutive 5-minute takes, judder question on the second | no thermal notice, judder unchanged | Still the row that decides filming tier vs clip tier. |

Also record the headset's Horizon build: PCA is reported broken outright on some
builds, and that is a cheaper explanation than any of the three above.
