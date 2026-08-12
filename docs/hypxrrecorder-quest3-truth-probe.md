# HypXR Recorder: Quest 3 MediaProjection truth probe

This feature-gated probe answers whether Meta Horizon's MediaProjection output
is suitable for a wearer-view `hypxrrecorder` backend. It records video only.
It does not request raw passthrough-camera access, record microphone audio, or
reuse a previous capture-consent result.

This is developer tooling, not the eventual authenticated WiVRn control and
transfer protocol. Every start command displays the Horizon system consent UI.

## Build

Build the customized client with the probe explicitly enabled:

```sh
./gradlew assembleReleaseDebuggable -Phypxr_recorder_probe=ON
```

Do not install it unattended. Installing replaces the running WiVRn client and
the system consent flow must be accepted in the headset.

## Attended controls

For the default local application ID:

```sh
package=org.meumeu.wivrn.local
activity=org.meumeu.wivrn.MainActivity

adb shell am start -n "$package/$activity" -a org.meumeu.wivrn.HYPXR_RECORD_START
# Accept the visible system capture prompt in the headset.

adb shell am start -n "$package/$activity" -a org.meumeu.wivrn.HYPXR_RECORD_STATUS
adb shell am start -n "$package/$activity" -a org.meumeu.wivrn.HYPXR_RECORD_STOP
```

The development-only wrapper runs the same commands:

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

The sidecar reports actual display dimensions/density, AVC, requested cadence,
encoded sample count, measured cadence, elapsed time, and stop/error reason.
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
| Consent focus | Start during an active WiVRn stream | Note pause/focus events and confirm stream/session survives |
| Projection revoke | Revoke capture using Horizon UI | Clean `.mp4`, `projection-revoked` reason, WiVRn survives |
| 72/90/120 Hz | Repeat at each supported headset refresh rate | Sidecar cadence and duplication/drop behavior documented |
| Ten-minute stability | Record motion and audio-disabled stream for 10 minutes | Valid MP4, bounded stop, no XR/session loss or thermal failure |

Also inspect whether the capture is an undistorted monoscopic casting view or a
lens/eye surface. A pass must not be described as an exact retinal capture
unless the recorded geometry demonstrates that.

## Known MVP limits

- AVC video only; audio is deliberately disabled.
- Recording stays local until explicitly pulled with ADB.
- The requested encoder cadence is 60 fps. The sidecar's measured cadence is
  authoritative for this probe.
- A process or device crash intentionally leaves `.mp4.partial`; it may not be
  playable because MP4 finalization did not complete.
- Production control, authenticated transfer/resume, desktop notifications,
  and the clean host-compositor backend remain future phases.
