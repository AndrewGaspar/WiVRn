package org.meumeu.wivrn;

import android.content.Intent;
import android.os.Bundle;

/**
 * Carries a {@link HypxrTakeRequest} and its {@link HypxrClockAnchor} across
 * the hops between the native client and the take service: content-provider
 * call, permission Activity, and foreground-service Intent.
 *
 * The same keys are readable with "adb shell am start ... --ez/--el", which is
 * the fallback path when there is no host control connection. An anchor given
 * that way is meaningless -- nothing sampled XrTime -- and the take says so
 * rather than pretending the timestamps are convertible.
 */
final class HypxrTakeExtras
{
	static final String EXTRA_TAKE_ID = "hypxr-take-id";
	/** Why this take is recording less than it was asked for, if it is. */
	static final String EXTRA_TAKE_NOTE = "hypxr-take-note";

	private HypxrTakeExtras()
	{
	}

	static HypxrTakeRequest requestFromBundle(Bundle extras)
	{
		if (extras == null)
			return HypxrTakeRequest.NONE;
		return new HypxrTakeRequest(
			extras.getBoolean(HypxrTakeRequest.EXTRA_CAMERAS, false),
			extras.getBoolean(HypxrTakeRequest.EXTRA_MIC, false),
			extras.getInt(HypxrTakeRequest.EXTRA_CAMERA_WIDTH, HypxrTakeRequest.UNSET),
			extras.getInt(HypxrTakeRequest.EXTRA_CAMERA_HEIGHT, HypxrTakeRequest.UNSET));
	}

	static HypxrTakeRequest requestFromIntent(Intent intent)
	{
		if (intent == null)
			return HypxrTakeRequest.NONE;
		return new HypxrTakeRequest(
			intent.getBooleanExtra(HypxrTakeRequest.EXTRA_CAMERAS, false),
			intent.getBooleanExtra(HypxrTakeRequest.EXTRA_MIC, false),
			intent.getIntExtra(HypxrTakeRequest.EXTRA_CAMERA_WIDTH, HypxrTakeRequest.UNSET),
			intent.getIntExtra(HypxrTakeRequest.EXTRA_CAMERA_HEIGHT, HypxrTakeRequest.UNSET));
	}

	static HypxrClockAnchor anchorFromBundle(Bundle extras)
	{
		if (extras == null)
			return HypxrClockAnchor.NONE;
		return new HypxrClockAnchor(
			extras.getLong(HypxrClockAnchor.EXTRA_XR_TIME_NS, 0),
			extras.getLong(HypxrClockAnchor.EXTRA_MONOTONIC_NS, 0),
			extras.getLong(HypxrClockAnchor.EXTRA_BOOTTIME_NS, 0));
	}

	static HypxrClockAnchor anchorFromIntent(Intent intent)
	{
		if (intent == null)
			return HypxrClockAnchor.NONE;
		return new HypxrClockAnchor(
			intent.getLongExtra(HypxrClockAnchor.EXTRA_XR_TIME_NS, 0),
			intent.getLongExtra(HypxrClockAnchor.EXTRA_MONOTONIC_NS, 0),
			intent.getLongExtra(HypxrClockAnchor.EXTRA_BOOTTIME_NS, 0));
	}

	static Bundle toBundle(HypxrTakeRequest request, HypxrClockAnchor anchor)
	{
		Bundle extras = new Bundle();
		extras.putBoolean(HypxrTakeRequest.EXTRA_CAMERAS, request.cameras);
		extras.putBoolean(HypxrTakeRequest.EXTRA_MIC, request.mic);
		extras.putInt(HypxrTakeRequest.EXTRA_CAMERA_WIDTH, request.cameraWidthPx);
		extras.putInt(HypxrTakeRequest.EXTRA_CAMERA_HEIGHT, request.cameraHeightPx);
		extras.putLong(HypxrClockAnchor.EXTRA_XR_TIME_NS, anchor.xrTimeNs);
		extras.putLong(HypxrClockAnchor.EXTRA_MONOTONIC_NS, anchor.monotonicNs);
		extras.putLong(HypxrClockAnchor.EXTRA_BOOTTIME_NS, anchor.boottimeNs);
		return extras;
	}

	static void putInto(Intent intent, HypxrTakeRequest request, HypxrClockAnchor anchor, String takeId)
	{
		intent.putExtra(HypxrTakeRequest.EXTRA_CAMERAS, request.cameras);
		intent.putExtra(HypxrTakeRequest.EXTRA_MIC, request.mic);
		intent.putExtra(HypxrTakeRequest.EXTRA_CAMERA_WIDTH, request.cameraWidthPx);
		intent.putExtra(HypxrTakeRequest.EXTRA_CAMERA_HEIGHT, request.cameraHeightPx);
		intent.putExtra(HypxrClockAnchor.EXTRA_XR_TIME_NS, anchor.xrTimeNs);
		intent.putExtra(HypxrClockAnchor.EXTRA_MONOTONIC_NS, anchor.monotonicNs);
		intent.putExtra(HypxrClockAnchor.EXTRA_BOOTTIME_NS, anchor.boottimeNs);
		if (takeId != null)
			intent.putExtra(EXTRA_TAKE_ID, takeId);
	}
}
