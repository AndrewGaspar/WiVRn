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

This channel controls and queries capture only. Completed videos remain on the
headset. ADB is still required by the current probe to pull recordings or read
device logs.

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
- Recording stays local until explicitly pulled with ADB.
- The guarded requested encoder cadence is 30 fps at an aspect-preserving
  maximum width of 1920 pixels. The sidecar's measured cadence is authoritative.
- A process or device crash intentionally leaves `.mp4.partial`; it may not be
  playable because MP4 finalization did not complete.
- Authenticated transfer/resume, desktop notifications, and the clean
  host-compositor backend remain future phases.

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
