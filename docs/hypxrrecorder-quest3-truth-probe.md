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
compositing. Development overrides are available for characterization:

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
- With `--while-streaming`, the transfer is a scavenger: it starts at 16 KiB
  every 40 ms, about 400 kB/s, and takes more only while the radio proves it
  can spare it.

The decision is made in the WiVRn driver process, which is the side that knows:
the encoders stamp a timestamp every time a frame starts going out, and video
counts as active for one second after the last frame. A session that starts or
ends in the middle of a transfer re-paces it in place, without restarting it.

#### The scavenger

A fixed trickle has to be chosen for the worst link the session might be on.
That is the right rate roughly never: on a quiet radio it leaves most of the
link unused and a ten-minute capture takes an hour to arrive, and on a bad one
even 400 kB/s is a rate someone chose rather than measured.

So the transfer measures instead. It has no claim on the airtime, so it does
not watch throughput and ask for a share; it watches how deep the queue in
front of it has become and gets out of the way before the video stream
notices. This is LEDBAT (RFC 6817), the algorithm BitTorrent uses to move
bulk data without anyone noticing, adapted to a control loop that runs once a
second and steers a chunk size rather than a congestion window.

Once per second, while a `--while-streaming` transfer is running, the driver
asks the kernel for `TCP_INFO` on the control connection -- the same
connection the chunks ride on, so its round trip is the round trip they are
queuing behind -- and reads `tcpi_rtt` and `tcpi_rttvar`. Nothing is added to
the wire for this: no probe packet, no new field, no protocol version change.

- **Base delay** is the smallest round trip seen in the last 60 seconds, kept
  as six 10-second minima so that "recently" expires. Expiry is not an
  optimization: a route change that genuinely raises the floor would otherwise
  look like permanent congestion and pin the transfer at its own floor for the
  rest of the session.
- **Queuing delay** is the current round trip minus that base.
- Under the **40 ms target**, the budget ramps additively, by up to 256 KiB/s
  per second, scaled down as the queue approaches the target. Wi-Fi carrying a
  video stream already runs a few tens of milliseconds deep; a target much
  below that would keep the transfer at its floor forever.
- Over the target, the budget is cut in proportion to the overshoot: one
  second at twice the target costs half the budget, which is also the most a
  single second can cost.
- The budget is clamped to **[400 kB/s, 4 MB/s]**. The floor is the sip that
  shipped before the controller and is the one rate measured against a real
  session, so nothing may starve below it. The ceiling exists because a
  scavenger that ramps without one eventually finds the limit by causing the
  harm it exists to avoid.

Two asymmetries are deliberate. The ramp only believes the link is quiet when
the *minimum of the last four samples* says so, while the backoff acts on the
*newest* sample: yield fast, take back slowly. And overshoot smaller than the
kernel's own `tcpi_rttvar` (capped at 20 ms) is not acted on, so a link that
naturally swings by tens of milliseconds does not read its own jitter as
congestion.

The budget is turned back into the only thing the headset understands, a
`{chunk_size, chunk_interval_ms}` pair, by keeping the 40 ms interval and
moving the chunk: 16 KiB at the floor, 163 KiB at the ceiling, both inside the
[4 KiB, 1 MiB] range the headset clamps to. The interval only moves
for a budget that 40 ms cannot express. Since the interval is a gap *between*
chunks and the chunk itself also takes time on the wire, the rate that happens
is at or under the budget, never over it.

Re-pacing uses the mechanism that was already there: the same `recorder_pull`
packet with the same `request_id`, which the headset applies in place, at the
same one-change-per-second limit. When a session starts mid-transfer the
budget drops to the floor immediately and the controller starts over, having
forgotten what the link looked like before there was video on it; the base
delay it learned about the path survives. When the session stops, the transfer
goes back to full rate as before.

**Fallback.** If `getsockopt(TCP_INFO)` cannot answer -- a transport that is
not TCP, a kernel that does not fill in the fields -- there is no delay signal
and therefore no scavenging. The transfer keeps the fixed 400 kB/s sip for the
rest of its life, which is exactly the behaviour that shipped before, and logs
one line saying so.

**What it logs.** Budget changes, at most one line every five seconds:

```
Recorder transfer 3: base 12.4 ms, queuing 3.1 ms, budget 1680 kB/s (68608 bytes every 40 ms)
Recorder transfer 3: no TCP_INFO on the control connection, holding the transfer at 400 kB/s
```

The headset answers each re-pace with its own line, which is what proves the
change was applied rather than merely sent:

```
recorder transfer 3 re-paced to 68608 bytes every 40 ms
```

The unit tests in `server/driver/test/test_hypxr_transfer_pacer.cpp` cover the
controller itself: the ramp under a flat round trip, the multiplicative
backoff under an inflated one, base-delay expiry after a route change, the
jitter deadband, the floor and ceiling clamps, and the budget-to-chunk
derivation across the whole budget range. The controller takes its clock as an
argument, so none of it waits.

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
| With list and pull | `0x593b34ecc1a02b60` |

A client and a server from different sides of this change refuse each other at
the handshake with an incompatible-version error. Deploy the APK and the host
server as a pair.

The scavenger did not change that hash, and it is not allowed to: it only
chooses different values for fields `recorder_pull` already carries. A server
with the controller and a client without it interoperate, because there is no
"without it" on the client -- the headset was always told its pacing by the
server.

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
elapsed time, and stop/error reason. An eight-second encoded-frame progress
watchdog finalizes the recording instead of leaving a silently wedged capture.
This watchdog proves only that MediaCodec is producing samples. It cannot
detect stale source pixels or packed-SBS escaping HypXRland's per-eye path; the
host invariants below remain mandatory.
The implementation keeps the `.partial` name until the muxer stops cleanly and
then renames it to `.mp4`.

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
- `pull` prints no progress while it runs. The size is printed before the
  transfer starts, but a long transfer is silent until it finishes, and a
  `--while-streaming` transfer no longer has a predictable duration: its rate
  is whatever the link turned out to be able to spare. The server log is the
  place to watch it.
- The host verifies the digest in the main loop, which blocks it for the time
  it takes to hash the file (well under a second per gigabyte). The driver
  process, which carries video, is not involved.
- The guarded requested encoder cadence is 30 fps at an aspect-preserving
  maximum width of 1920 pixels. The sidecar's measured cadence is authoritative.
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
| 8 | Repeat step 7 with `--while-streaming` | Transfer completes; wearer sees no judder; HypXRland monitors keep updating; digest matches |
| 9 | Start a full-rate pull while idle, then launch an OpenXR app mid-transfer | Server log shows `re-paced`, the transfer continues without restarting, digest matches |
| 10 | Disconnect the headset mid-transfer | `wivrnctl` fails with a disconnect error, a nonzero `.<name>.part` remains, and the recorder is not wedged: `recorder status` still answers |
| 11 | Reconnect and pull the same recording again | Server log shows a nonzero start offset, the transfer resumes, digest matches, file plays |
| 12 | Pull the same recording once more | Refused with `already exists`, the existing file is untouched |
| 13 | `wivrnctl recorder pull ../../etc/passwd` and `wivrnctl recorder pull /etc/passwd` | Both fail with `not a recording name`, nothing written or read |

For steps 8 and 9, watch the same HypXRland stereo invariants the consent-focus
row above requires: a throttled transfer must not change per-eye sub-image
submission or stall monitor damage.

### Attended validation: the scavenger

Nothing here is established by a host build either. The unit tests prove the
controller does what it was told; only a real radio proves it was told the
right thing. Run this donned, during a real session, with a capture of at
least a few hundred megabytes so the transfer lasts long enough to watch.

Watch the server log while it runs:

```sh
journalctl --user -fu wivrn -o cat | grep -i 'recorder transfer'
```

| # | Step | Pass evidence |
|---|---|---|
| S1 | Start an OpenXR app, sit still in a quiet room, `wivrnctl recorder pull --latest --while-streaming` | First budget line appears within a few seconds; `base` settles to a plausible Wi-Fi round trip (single-digit to low tens of ms) and stays there; `queuing` near zero |
| S2 | Keep watching for a minute | Budget lines climb from 400 kB/s toward 4 MB/s, never above it, and no line is closer than five seconds to the one before it; the headset logs a matching `re-paced to N bytes every 40 ms` for each |
| S3 | While it is climbing, make the stream work: turn your head fast, fill both eyes with motion, or run something that spikes the bitrate | Budget falls, by up to half per line, within a second or two of the queuing delay rising; `queuing` in the log is visibly above 40 ms when it does |
| S4 | Throughout S1-S3, attend to the image, not the log | No judder, no dropped frames, no monitor that stops updating. This is the acceptance criterion; the numbers only explain it |
| S5 | Walk the headset away from the access point until the link is genuinely poor | Budget goes to 400 kB/s and stays there. It must not go below: `budget 400 kB/s` is the floor, and a smaller number is a bug |
| S6 | Return, wait for the transfer to finish | `pull` reports a matching digest; the file plays |
| S7 | Start a full-rate pull while idle, then launch an OpenXR app mid-transfer | `re-paced: throttled, session started streaming` appears, followed by budget lines starting from 400 kB/s -- not from whatever the idle transfer was doing |
| S8 | Quit the app mid-transfer | `re-paced: full rate, streaming stopped`, and no further budget lines until video comes back |

If `no TCP_INFO on the control connection` appears instead of budget lines, the
scavenger is not running and everything above degrades to the old fixed sip.
That line is a report, not a failure of the transfer: the transfer still
completes, at 400 kB/s.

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
