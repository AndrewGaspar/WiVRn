package org.meumeu.wivrn;

import android.content.Intent;
import android.os.Bundle;

/**
 * Carries a {@link HypxrCaptureRequest} across the hops between the native
 * client and the capture service: content-provider call, consent Activity, and
 * foreground-service Intent.
 *
 * The same keys are readable with "adb shell am start ... --ei", which is the
 * fallback path when there is no host control connection.
 */
final class HypxrCaptureExtras
{
	private HypxrCaptureExtras()
	{
	}

	static HypxrCaptureRequest fromBundle(Bundle extras)
	{
		if (extras == null)
			return HypxrCaptureRequest.NONE;
		return new HypxrCaptureRequest(
			extras.getInt(HypxrCaptureRequest.EXTRA_MAX_WIDTH_PX, HypxrCaptureRequest.UNSET),
			extras.getInt(HypxrCaptureRequest.EXTRA_FRAME_RATE, HypxrCaptureRequest.UNSET),
			extras.getInt(HypxrCaptureRequest.EXTRA_BIT_RATE_BPS, HypxrCaptureRequest.UNSET));
	}

	static HypxrCaptureRequest fromIntent(Intent intent)
	{
		if (intent == null)
			return HypxrCaptureRequest.NONE;
		return new HypxrCaptureRequest(
			intent.getIntExtra(HypxrCaptureRequest.EXTRA_MAX_WIDTH_PX, HypxrCaptureRequest.UNSET),
			intent.getIntExtra(HypxrCaptureRequest.EXTRA_FRAME_RATE, HypxrCaptureRequest.UNSET),
			intent.getIntExtra(HypxrCaptureRequest.EXTRA_BIT_RATE_BPS, HypxrCaptureRequest.UNSET));
	}

	static Bundle toBundle(HypxrCaptureRequest request)
	{
		Bundle extras = new Bundle();
		extras.putInt(HypxrCaptureRequest.EXTRA_MAX_WIDTH_PX, request.maxWidthPx);
		extras.putInt(HypxrCaptureRequest.EXTRA_FRAME_RATE, request.frameRate);
		extras.putInt(HypxrCaptureRequest.EXTRA_BIT_RATE_BPS, request.bitRateBps);
		return extras;
	}

	static void putInto(Intent intent, HypxrCaptureRequest request)
	{
		intent.putExtra(HypxrCaptureRequest.EXTRA_MAX_WIDTH_PX, request.maxWidthPx);
		intent.putExtra(HypxrCaptureRequest.EXTRA_FRAME_RATE, request.frameRate);
		intent.putExtra(HypxrCaptureRequest.EXTRA_BIT_RATE_BPS, request.bitRateBps);
	}
}
