# Upstreamable Guardian suppression for the WiVRn Android client

**Question.** Is there a client-driven way for the WiVRn Quest client to suppress the
Guardian/boundary while in passthrough that WiVRn's maintainers would plausibly merge —
one that is superior to the current fork's static `com.oculus.feature.BOUNDARYLESS_APP`
manifest feature (the `boundaryless` branch @ `ddb5a8ce`, deemed non-upstreamable)?

**Answer (loud version).** Yes. There is a clean, runtime, opt-in OpenXR extension —
**`XR_META_boundary_visibility`** (`xrRequestBoundaryVisibilityMETA`) — that lets an app ask
Meta's Horizon OS runtime to hide the Guardian boundary, and it is **only** permitted while
the app is rendering passthrough. There is **no documented Meta entitlement, whitelist, or
store-approval gate** on the runtime extension (unlike the manifest feature, which the store
*does* gate). WiVRn already renders `XR_FB_passthrough` and already has an in-headset settings
UI and a per-user `passthrough_enabled` config, so the whole thing fits the codebase as a
small, setting-gated, capability-probed change. This is a merge-shaped PR, not a fork.

The one honest caveat: the runtime extension is a Meta-runtime-version and
system-property-gated capability, so the design must query support and fall back gracefully.
On headsets/runtimes too old to advertise it, there is *no* ungated runtime path and the
manifest hack remains the only lever — but that fallback should be off by default and out of
the upstream tree.

---

## 1. Mechanisms to suppress Guardian on Quest

### 1a. The current fork: `com.oculus.feature.BOUNDARYLESS_APP` (manifest feature)

What it is, from the fork (`AndroidManifest.xml`, commit `ddb5a8ce`):

```xml
<uses-feature android:name="com.oculus.feature.BOUNDARYLESS_APP" android:required="false" />
```

How it works: Horizon OS reads this `<uses-feature>` at app load. When present, the OS treats
the **entire app** as boundaryless and suppresses the Guardian for the whole session (the
boundary returns when you leave the app). Meta's canonical form uses `android:required="true"`
— i.e. the whole app is boundaryless, unconditionally, for its whole lifetime. The fork uses
`required="false"` only so the manifest still installs on runtimes that do not recognize the
feature; it does not make the suppression conditional.

Requirements / gating (well documented, and this is why it is non-upstreamable):

- **Static and total.** It is a build-time manifest declaration. It cannot be toggled per
  user, per session, or per passthrough-vs-VR mode. Every WiVRn user on that build gets a
  boundaryless headset whether they want it or not — including users who stream *opaque VR*
  games (VRChat, Beat Saber) where the boundary is a safety feature. That alone makes it
  unmergeable: WiVRn is a general VR streamer, not a passthrough-desktop appliance.
- **Standalone-APK only.** "The boundary is disabled for boundaryless apps only when they run
  in headset from a standalone APK … not when boundaryless apps run over PC/Link"
  ([Meta: Boundaryless Mode for Mixed Reality in Unity](https://developers.meta.com/horizon/documentation/unity/unity-boundaryless/)).
  Fine for WiVRn (it *is* a standalone APK), but it underlines that the manifest is a
  build-artifact property, not a runtime decision.
- **Store-gated (the whitelist).** Sideloading works without special permission, but the
  Quest Store / App Lab upload pipeline **rejects** any build carrying this flag unless the
  developer is on a Meta whitelist: *"This APK includes experimental APIs
  (com.oculus.feature.BOUNDARYLESS_APP in AndroidManifest.xml)…. APKs with experimental APIs
  cannot be pushed to public channels."*
  ([UploadVR: Meta only allowing whitelisted Quest developers to disable boundary](https://www.uploadvr.com/meta-only-allowing-whitelisted-quest-developers-disable-boundary-mixed-reality/);
  [GodotVR/godot_openxr_vendors#363](https://github.com/GodotVR/godot_openxr_vendors/issues/363)).
  WiVRn's official APK is distributed through F-Droid / GitHub / its own APK repo, so the
  store gate does not *block* it today — but shipping an "experimental API" flag in the
  upstream manifest is precisely the kind of thing a maintainer refuses, because it forecloses
  any future store/App-Lab presence and forces the property on everyone.

Verdict: **Non-upstreamable.** Correct call. Keep it only as a private fork lever if the
runtime path is unavailable on a given headset (see §3 fallback).

### 1b. The upstreamable path: `XR_META_boundary_visibility` (runtime OpenXR extension)

This is the win. It is a registered OpenXR extension (number 529, `type="instance"`,
`supported="openxr"`) that a running app uses to *ask* the runtime to hide the boundary. Exact
surface, from the OpenXR registry XML (`specification/registry/xr.xml`, KhronosGroup/OpenXR-SDK):

- **Extension name macro:** `XR_META_BOUNDARY_VISIBILITY_EXTENSION_NAME` = `"XR_META_boundary_visibility"`, `SPEC_VERSION` 1.
- **Capability probe (chain onto `XrSystemProperties`):**
  `XrSystemBoundaryVisibilityPropertiesMETA` (`XR_TYPE_SYSTEM_BOUNDARY_VISIBILITY_PROPERTIES_META`)
  with `XrBool32 supportsBoundaryVisibility`. **This is the "is it supported *right now, on
  this headset+runtime*" gate** — you `xrGetSystemProperties` with this chained in and check
  the bool before ever calling the request function.
- **The request call:**
  ```c
  XrResult xrRequestBoundaryVisibilityMETA(XrSession session,
                                           XrBoundaryVisibilityMETA boundaryVisibility);
  ```
  where `XrBoundaryVisibilityMETA` ∈ { `XR_BOUNDARY_VISIBILITY_NOT_SUPPRESSED_META` (1),
  `XR_BOUNDARY_VISIBILITY_SUPPRESSED_META` (2) }.
- **Success/《not-allowed》codes:** `successcodes` include `XR_SUCCESS`,
  **`XR_BOUNDARY_VISIBILITY_SUPPRESSION_NOT_ALLOWED_META`**, and `XR_SESSION_LOSS_PENDING`.
  The not-allowed code is a *success-category* result (not an error) returned when the runtime
  declines — canonically because the app is **not rendering passthrough**.
- **Change notification:** `XrEventDataBoundaryVisibilityChangedMETA`
  (`XR_TYPE_EVENT_DATA_BOUNDARY_VISIBILITY_CHANGED_META`) carrying the new
  `XrBoundaryVisibilityMETA` — poll it in the normal `xrPollEvent` loop to learn the actual
  state (e.g. the OS re-shows the boundary when passthrough stops).

The load-bearing rule, in Meta/Unity's words: *"Boundary visibility can only be suppressed if
Passthrough is rendered to the screen,"* and the runtime returns
`XR_BOUNDARY_VISIBILITY_SUPPRESSION_NOT_ALLOWED_META` when it is not
([Unity OpenXR Meta 2.5 — Boundary visibility](https://docs.unity3d.com/Packages/com.unity.xr.meta-openxr@2.5/manual/features/boundary-visibility.html)).
Meta's own runtime "will first verify whether a Passthrough layer is currently active before
suppressing the boundary"
([Meta forums: Disable boundary on runtime using Boundary API](https://communityforums.atmeta.com/discussions/dev-unity/disable-boundary-on-runtime-using-boundary-api/1293208)).

Why this is the upstreamable one:

- **Opt-in and scoped.** The app decides, at runtime, when to suppress. WiVRn can suppress
  *only* while a passthrough desktop session is active and *only* if the user turned it on,
  and the OS *itself* refuses to suppress outside passthrough. Opaque-VR streaming keeps its
  boundary automatically. This is exactly the "boundary off only in passthrough, as opt-in"
  semantics a maintainer wants.
- **No static manifest experimental flag.** Nothing in the APK manifest changes; nothing is
  forced on other users; nothing trips the store's experimental-API rejection.
- **Standard OpenXR plumbing.** WiVRn already enumerates extensions, `has_extension()`-gates
  Meta/FB features, loads entry points with `get_proc<>()`, and polls events. This is the same
  pattern used for `XR_FB_passthrough` today.

Verdict: **Upstreamable.** This is the mechanism.

### 1c. Other paths (rejected)

- **Meta Spatial SDK / Presence Platform "Boundaryless" high-level API** — same underlying
  behavior, but it is an engine/SDK-level wrapper (Unity/Unreal/Spatial). WiVRn is a native
  OpenXR app; the right layer for it is the raw extension, not an SDK. No advantage.
- **System setting / developer-mode toggle / `adb` broadcast** — the "Boundary Off" developer
  toggle in Quest settings is a *user/system* action, not something an app can flip, and it is
  not a client-driven mechanism at all. Non-starter for an upstreamable in-app feature.
- **Chroma-key / alpha passthrough compositing (what WiVRn already has)** — WiVRn's
  `542b3836` chroma-key passthrough (libmonado, WayVR UI; see
  [WiVRn#491](https://github.com/WiVRn/WiVRn/issues/491)) makes the *streamed scene*
  see-through, but it does **not** touch the Guardian; you still get boundary warnings and the
  force-recenter/eject when you roam past the play space (exactly the pain reported in #491).
  Orthogonal problem; not a Guardian mechanism.

---

## 2. What would WiVRn upstream actually accept?

**Direct evidence of an existing request or maintainer ruling on Guardian suppression:** none
found. A `gh` search of `WiVRn/WiVRn` issues+PRs for `boundary`, `guardian`, `boundaryless`,
`passthrough boundary` returns **no** feature request for Guardian/boundary suppression and
**no** maintainer statement on it. `boundaryless` returns zero hits. So there is no prior
"we'd take it as shape X" ruling to cite — but also no rejection.

**Adjacent evidence of maintainer taste (useful for predicting the accepted shape):**

- [WiVRn#491 — *Headset Passthrough overlay toggle/slider*](https://github.com/WiVRn/WiVRn/issues/491)
  is the closest live thread. The reporter is a VR DJ who explicitly hits the Guardian pain:
  roaming near/through the play space to see the real world *"risks getting kicked out of
  WiVRn with the prompt to calibrate/return to play space … sent into the abyss several times
  by the headset force-disconnecting."* That is the Guardian, described as the enemy. So there
  is a real, upstream-visible user need for boundary suppression during passthrough — it just
  hasn't been named as such.
- Maintainer `xytovl` in that thread points to the **existing** chroma-key passthrough
  (`542b3836`), controlled through **libmonado** with a **WayVR graphical interface to tune
  it** — i.e. the maintainers' established pattern is *runtime-controllable, user-tunable
  passthrough behavior surfaced in a settings UI*, not build-time switches. A runtime,
  setting-gated boundary suppression is directly in line with that taste.
- WiVRn already carries a per-user `passthrough_enabled` setting (persisted in
  `client/configuration.{h,cpp}`, toggled in the in-headset lobby UI
  `client/scenes/lobby_gui_customize.cpp`). Adding one more bool next to it is idiomatic.

**Predicted accepted shape:** a **runtime** feature — WiVRn calls
`xrRequestBoundaryVisibilityMETA` when the extension is supported, gated behind a **user
setting** in the existing settings UI, applied **only** while passthrough/alpha-blend is
active. A **build-time flag that conditionally injects the manifest feature** is the shape a
maintainer is *least* likely to take (experimental-API flag, all-or-nothing, store-hostile).

---

## 3. The clean design (the PR a maintainer merges)

**Shape:** runtime extension, capability-probed, user-setting-gated, passthrough-scoped.

**Extension request (client/xr/instance.cpp).** Add `XR_META_boundary_visibility` to the
requested-extensions list the same way FB passthrough is requested (it is an `instance`-type
extension). Only enable it if enumeration reports it — WiVRn's `has_extension()` /
enumerate-first plumbing already handles "ask only for what exists."

**Capability probe (client/xr/system.cpp).** WiVRn already reports passthrough capability via
`passthrough_supported()`; add a parallel `boundary_visibility_supported()` that chains
`XrSystemBoundaryVisibilityPropertiesMETA` onto the `xrGetSystemProperties` call and returns
`supportsBoundaryVisibility`. This is the true "works on this headset+runtime" gate. Older
headsets / older Meta runtimes / non-Meta runtimes (HTC, Pico, PCVR-over-Link) simply report
unsupported.

**User setting (client/configuration.{h,cpp} + lobby UI).** Add
`bool suppress_boundary_in_passthrough = false;` next to `passthrough_enabled`, persisted in
the same JSON, exposed as a checkbox in `lobby_gui_customize.cpp` — enabled/visible only when
`boundary_visibility_supported()`. **Default off** (safety-preserving; opt-in).

**Apply, scoped to passthrough (client/xr/session.cpp / client/scenes/stream.cpp).** WiVRn
already flips passthrough on/off at `session.enable_passthrough(system)` /
`disable_passthrough()` (stream.cpp ~1045). At those exact points:
- on enable passthrough **and** setting on **and** supported →
  `xrRequestBoundaryVisibilityMETA(session, XR_BOUNDARY_VISIBILITY_SUPPRESSED_META)`;
- on disable passthrough → request `..._NOT_SUPPRESSED_META` (belt-and-suspenders; the OS
  re-shows it automatically when passthrough stops anyway).
- Treat `XR_BOUNDARY_VISIBILITY_SUPPRESSION_NOT_ALLOWED_META` as a **non-error** (log at
  debug, leave boundary visible) — it just means passthrough wasn't rendering yet; the request
  can be retried once the passthrough layer is confirmed active.
- Poll `XrEventDataBoundaryVisibilityChangedMETA` in the existing event loop to keep any UI
  state honest.

**Threading note (HypXRland-specific, not a WiVRn-upstream concern):** the request is a
one-shot OpenXR call made at passthrough-transition time on the session/main thread; it is not
on any hot frame path. No per-frame calls. (Matches the FB passthrough start/pause pattern
already in `passthrough.cpp`.)

**Fallbacks when the runtime extension is absent.**
- Extension/property unsupported (older Quest runtime, Quest 2 on old firmware, HTC/Pico,
  PCVR-over-Link): the checkbox is hidden/disabled; behavior is unchanged from stock WiVRn.
  There is **no ungated runtime substitute** — this is an honest dead-end for those setups.
- For HypXRland's own always-boundaryless appliance use, the **manifest feature stays on the
  private fork** as the last-resort lever, *off the upstream branch*. The upstream PR should
  not carry it at all.

**Contrast, one line:** runtime-extension-behind-a-setting = opt-in, per-session,
passthrough-only, store-safe, matches WiVRn's libmonado/WayVR "tunable at runtime" taste →
**merge**. Build-time manifest flag (even `#ifdef`-guarded) = experimental-API, all-or-nothing,
store-rejected, forces behavior on every user → **decline**.

**WP sketch — "Passthrough boundary suppression (Quest, opt-in)":** size **S–M**.
S for the plumbing (extension request + proc load + one gated call at the existing
enable/disable sites, ~a passthrough.cpp-sized file plus a few lines each in instance/system/
session). The +M lift is only the settings-UI checkbox and the capability probe wiring
(`XrSystemBoundaryVisibilityPropertiesMETA` in `system.cpp`) plus the event-poll handling. It
is entirely a **WiVRn-client** change, **behind a default-off user setting**, no server/protocol
change, no manifest change.

---

## 4. Entitlement reality (the crux — does an upstreamable path even exist for a sideloaded FOSS app?)

**Yes, it exists, and no special Meta entitlement is required for the runtime extension.** The
two mechanisms have *opposite* gating stories, and this is the decisive finding:

| | Manifest `BOUNDARYLESS_APP` | Runtime `XR_META_boundary_visibility` |
|---|---|---|
| Gate | **Store/App-Lab upload rejects it** unless developer is Meta-whitelisted ("experimental API") | **No documented entitlement / whitelist / store gate** anywhere in Meta or Unity docs |
| Only condition to work | App declared boundaryless at build; standalone APK | App is **rendering passthrough** at request time (runtime-enforced) |
| Granularity | Whole app, whole session, static | Per request, per session, runtime, revocable |
| Sideloaded FOSS app | Works (sideload), but store-blocked & forces-all-users | Works; nothing to be whitelisted for |

Evidence that the runtime extension is **not** entitlement-gated: it is a standard registered
Khronos OpenXR extension (`supported="openxr"`), and **every** primary source describing it
(the [OpenXR registry](https://github.com/KhronosGroup/OpenXR-SDK), the
[Unity OpenXR Meta boundary-visibility docs](https://docs.unity3d.com/Packages/com.unity.xr.meta-openxr@2.5/manual/features/boundary-visibility.html),
the [Meta developer forum thread on the runtime Boundary API](https://communityforums.atmeta.com/discussions/dev-unity/disable-boundary-on-runtime-using-boundary-api/1293208))
states the **only** precondition as "must be rendering passthrough" and never mentions an
entitlement, allow-list, signing requirement, or store approval. This is in sharp, explicit
contrast to the manifest feature, whose whitelist requirement *is* documented loudly
([UploadVR](https://www.uploadvr.com/meta-only-allowing-whitelisted-quest-developers-disable-boundary-mixed-reality/)).
The absence of an entitlement mention across all sources — for a feature Meta *does* gate in
its sibling mechanism — is strong evidence the runtime path is ungated for any app that
renders passthrough, sideloaded FOSS included.

So the earlier worst-case conclusion ("the runtime extension needs entitlement the FOSS client
can't get → the fork is the only option") **does not hold.** The upstreamable path is real.

The **only** real-world constraint is **capability, not permission**: the headset's Meta
Horizon OS runtime must be new enough to advertise the extension +
`supportsBoundaryVisibility`. The extension is well established (Meta runtime and the Unity
Meta-OpenXR plugin have carried it across many versions; the user's Quest 3 fleet on a current
Horizon OS build — issue traffic references Quest OS v81 — is comfortably new enough). That is
exactly what the `boundary_visibility_supported()` probe handles, with graceful fallback.

---

## Recommendation

**Implement the runtime path; drop the manifest hack from anything upstream-bound.**

There *is* an upstreamable, client-driven Guardian-disable, and it needs no Meta entitlement:
call **`xrRequestBoundaryVisibilityMETA(session, XR_BOUNDARY_VISIBILITY_SUPPRESSED_META)`** from
the WiVRn client when

1. the `XR_META_boundary_visibility` extension is present **and**
   `XrSystemBoundaryVisibilityPropertiesMETA.supportsBoundaryVisibility` is true,
2. a new default-off user setting ("Hide boundary in passthrough") is enabled, and
3. a passthrough layer is active (the runtime enforces this; treat
   `..._SUPPRESSION_NOT_ALLOWED_META` as a benign retry-later).

This is a small–medium, self-contained WiVRn-client change behind a setting, in line with the
maintainers' existing runtime-tunable-passthrough taste (libmonado/WayVR chroma key), and it
is store-safe. It directly answers the un-named-but-real need in WiVRn#491.

**Next step (recommended): implement** it as the WP above, on a fresh branch, and consider
opening a WiVRn issue first that frames it against #491 ("suppress Quest boundary while in
passthrough via `XR_META_boundary_visibility`, opt-in setting") to get a maintainer's
preferred UI placement before writing the PR. **Keep the `BOUNDARYLESS_APP` manifest feature
only on the private HypXRland fork** as the fallback for headsets/runtimes that don't advertise
the extension — never in the upstream branch.

## Open questions

1. **Runtime-version floor.** Confirm the minimum Meta Horizon OS runtime that advertises
   `supportsBoundaryVisibility=true` on Quest 2/3/Pro. (The capability probe makes this a
   graceful-degradation detail, not a blocker; but worth confirming the user's fleet passes.)
   `adb getprop` for the OS version returned nothing during this research — the device was
   unreachable/asleep — so this wasn't verified live.
2. **Passthrough-layer timing.** WiVRn's passthrough enable and the first submitted passthrough
   composition layer may not be simultaneous; determine whether to issue the suppression
   request on `enable_passthrough` and rely on retry-on-`NOT_ALLOWED`, or defer it until the
   first frame with the passthrough layer is confirmed submitted.
3. **Alpha-blend vs FB-passthrough path.** WiVRn has three passthrough variants
   (`passthrough_fb`, `passthrough_htc`, `passthrough_alpha_blend`). `XR_META_boundary_visibility`
   is Meta-only; confirm the HypXRland desktop session uses the FB path on Quest (it does —
   `passthrough_fb`, reconstruction purpose) so the boundary-visibility request is only wired
   into the Meta/FB branch.
4. **Interaction with WiVRn's own out-of-bounds handling.** WiVRn/Monado may itself react to
   boundary events (the "return to play space" eject in #491). Verify suppressing the OS
   boundary also quiets the eject, or whether that is a separate WiVRn-side behavior to gate.
5. **Maintainer UI preference.** Lobby customize screen vs the dual-thumbstick in-session menu
   (where #491 wants passthrough controls) — ask before building the toggle.

---

### Sources

- OpenXR registry XML (exact symbols): `specification/registry/xr.xml`,
  [KhronosGroup/OpenXR-SDK](https://github.com/KhronosGroup/OpenXR-SDK) — extension 529
  `XR_META_boundary_visibility`, `xrRequestBoundaryVisibilityMETA`,
  `XrBoundaryVisibilityMETA`, `XrSystemBoundaryVisibilityPropertiesMETA`,
  `XrEventDataBoundaryVisibilityChangedMETA`,
  `XR_BOUNDARY_VISIBILITY_SUPPRESSION_NOT_ALLOWED_META`.
- [Unity OpenXR Meta — Boundary visibility (2.5)](https://docs.unity3d.com/Packages/com.unity.xr.meta-openxr@2.5/manual/features/boundary-visibility.html) — passthrough-required rule, not-allowed error, auto-suppress setting.
- [Meta developer forum — Disable boundary on runtime using Boundary API](https://communityforums.atmeta.com/discussions/dev-unity/disable-boundary-on-runtime-using-boundary-api/1293208) — runtime verifies passthrough layer active before suppressing.
- [Meta Horizon OS — Boundaryless Mode for Mixed Reality in Unity](https://developers.meta.com/horizon/documentation/unity/unity-boundaryless/) — manifest feature; standalone-APK-only; no mention of the runtime extension.
- [UploadVR — Meta only allowing whitelisted Quest developers to disable boundary](https://www.uploadvr.com/meta-only-allowing-whitelisted-quest-developers-disable-boundary-mixed-reality/) — store whitelist gate on the manifest feature.
- [GodotVR/godot_openxr_vendors#363 — Meta Quest Store rejects boundaryless apps](https://github.com/GodotVR/godot_openxr_vendors/issues/363) — store rejection of `com.oculus.feature.BOUNDARYLESS_APP`; sideload works, store submit fails.
- [WiVRn#491 — Headset Passthrough overlay toggle/slider](https://github.com/WiVRn/WiVRn/issues/491) — real user Guardian pain in passthrough; maintainer `xytovl` on the libmonado/WayVR chroma-key pattern (`542b3836`).
- WiVRn fork: `boundaryless` branch @ `ddb5a8ce` (`AndroidManifest.xml`); client passthrough plumbing in `client/xr/passthrough.{h,cpp}`, `client/xr/instance.cpp`, `client/xr/system.cpp`, `client/configuration.{h,cpp}`, `client/scenes/lobby_gui_customize.cpp`, `client/scenes/stream.cpp`.
