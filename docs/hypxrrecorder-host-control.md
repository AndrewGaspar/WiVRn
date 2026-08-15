# HypXR Recorder host control carrier

This branch carries the host half of the experimental Quest 3 HypXR Recorder
control path. It deliberately does not contain the recorder-enabled Android
client. The paired client and the full capture/characterization documentation
live in `/home/ajg/code/wivrn-wt-hypxrrecorder` on branch
`hypxrrecorder-quest3`.

## Architecture and operation

The control route is:

```text
wivrnctl recorder start|stop|status
  -> WiVRn session D-Bus
  -> WiVRn main/driver Unix socket
  -> encrypted WiVRn TCP control connection
  -> Quest native client
  -> private same-UID Android provider in :hypxrrecorder
```

The path removes the need to keep USB debugging or ADB connected for recorder
control. It does not remove Android's user-consent boundary: every `start`
opens Horizon's visible MediaProjection prompt, which the wearer must accept.
The one-time token is never reused. `start` returning `waiting for headset
consent` means only that the request reached the Quest and the consent Activity
was launched. Only `status` returning `recording` proves that the encoder and
MediaProjection session became active.

Use the matched host CLI and server while the recorder-enabled client is
connected:

```sh
wivrnctl recorder start
# The wearer accepts the prompt in the headset.
wivrnctl recorder status
wivrnctl recorder stop
```

Successful responses report `idle`, `requesting_consent`, `starting`,
`recording`, or `stopping`, followed by detail and an output path when present.
`stop` is idempotent when already idle. A consent rejection or persisted
asynchronous recorder failure returns a nonzero CLI status even if the recorder
has recovered to `idle`; its detail and any partial/final output path are
preserved in the D-Bus error. Disconnection, driver exit, send failure,
unsupported APK, disabled encryption, overload, and the five-second headset
response timeout also fail the pending D-Bus call instead of hanging it.

The control channel must be encrypted. WiVRn authenticates the headset public
key to the host, but the Quest client does not pin a long-lived host key. This
must not be described as mutual host authentication. The visible Android
capture prompt remains the authorization boundary for each recording.

Control and status are ADB-free; file transfer and device-log collection are
not. Recordings remain in the app-specific `Movies/HypXRRecorder` directory on
the headset and the current probe still requires ADB to pull them. This carrier
adds neither authenticated transfer/resume nor automatic desktop retrieval.

## Source and build provenance

The host-only carrier on `xg-round-6` consists of:

- `5e689ebd`: packet schema, D-Bus method, main/driver forwarding, and
  `wivrnctl recorder`;
- `4a6ba9f9`: pending-call cleanup and hardened error/status handling.

The handoff commit is
`4a6ba9f986c6b0e2f02826189694da1b26bfe2b6`. It retains the branch's cross-GPU
and Monado carriers; recorder integration did not change `patches/` or
`monado-rev`.

Rebuild the two host artifacts from an already configured server build tree:

```sh
cmake --build build-server --target wivrn-server wivrnctl -j2
```

The recorder packet round-trip target must also pass in a test-enabled build:

```sh
cmake --build <test-build> --target recorder-packets
<test-build>/common/recorder-packets
```

The primary `build-server` tree used for this handoff was configured without
the `recorder-packets` target. Its server and CLI targets built successfully;
the same packet schema passed the round-trip test in an isolated test-enabled
build. Absence of the target in `build-server` is not a failed packet test.

The client must be built from recorder source commit
`1f4b5eda00cbb77f36234c99603645bdf0d65546` with:

```sh
env ANDROID_HOME=/home/ajg/Android/sdk \
    ./gradlew assembleReleaseDebuggable -Phypxr_recorder_probe=ON
```

Do not pair this host carrier with an older client and infer recorder failure
from `RecorderUnsupported`; the connected APK must advertise the matching
packet capability.

## Current machine deployment and rollback (2026-08-14)

This section is machine-specific handoff state, not a general installation
recipe.

| Artifact | Path | SHA-256 |
|---|---|---|
| Active server from `xg-round-6` | `/home/ajg/code/wivrn-xg/build-server/server/wivrn-server` | `f53ec9a15c136bb043f9ab3936cd515fc15585ad17a8b29a8b6de812237a2a14` |
| User-local matched CLI | `/home/ajg/.local/bin/wivrnctl` | `e6bbe0a19b62fd217239fcd8cc180a34446116d44fe807a1607f8cbd4c7f2fdb` |
| Installed recorder-enabled Quest APK | `/home/ajg/code/wivrn-wt-hypxrrecorder/build/outputs/apk/releaseDebuggable/wivrn-wt-hypxrrecorder-releaseDebuggable.apk` | `b34e4c0e6d417d3c32b3eaa7da8893d94ff6fa00df7089de7607061e174b4790` |

The installed APK was pulled from the Quest and byte-verified against the APK
digest above. Use `/home/ajg/.local/bin/wivrnctl` explicitly during handoff
validation so `/usr/bin/wivrnctl` cannot be selected by a different `PATH`.

Rollback artifacts are preserved under:

```text
/home/ajg/.local/state/hypxrland/recorder-control-20260814-GPmD4a/
```

| File | SHA-256 |
|---|---|
| `wivrn-server.before` | `af221f194fce7e6d9eed8d824807041efeb3d97cfbc934d3852f8de3afb9b22d` |
| `wivrnctl.before` | `3d8029e096c9884d1d38b82978eb060217f4ab7351f849e6adb2e21633e4da66` |
| `wivrn-quest.before.apk` | `e8c9f14afb62d80759148c1eddbfcbcb34e1579156c22ecd983b159863fa5405` |

Before rollback, verify these hashes. Stop the user WiVRn service, restore the
server and CLI together, reinstall `wivrn-quest.before.apk`, and restart only
the user WiVRn service. Do not overwrite a running server binary or reinstall
the client during an immersive session.

## Validation status

Host builds and packet round-trip tests passed. The paired recorder APK built,
its 20 recorder JVM tests passed, and its installed bytes matched the build
artifact. The deployed D-Bus/CLI path currently has only this expected
disconnected validation:

```sh
/home/ajg/.local/bin/wivrnctl recorder status
# call to RecorderCommand failed: no headset is connected
```

No attended recording has yet been demonstrated through the new control path.
The next agent must connect the headset, start capture, have the wearer accept
the visible consent prompt, poll until `status` reports `recording`, stop and
finalize, then inspect/pull the output with ADB. Until that succeeds, report the
feature as built, deployed, and awaiting attended validation—not as end-to-end
validated.
