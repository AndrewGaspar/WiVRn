# HypXR Recorder: Quest 3 MediaProjection truth probe

This feature-gated probe answers whether Meta Horizon's MediaProjection output
is suitable for a wearer-view `hypxrrecorder` backend. It records video only.
It does not request raw passthrough-camera access, record microphone audio, or
reuse a previous capture-consent result.

Every start command displays the Horizon system consent UI. Android does not
allow a previous MediaProjection consent token to be reused for a new capture.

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
