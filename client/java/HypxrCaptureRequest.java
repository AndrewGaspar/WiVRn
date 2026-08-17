package org.meumeu.wivrn;

import java.util.ArrayList;
import java.util.List;

/**
 * What the host asked this recording to capture, exactly as it arrived.
 *
 * A value of {@link #UNSET} means the host asked for nothing and the value the
 * APK was built with is used, so a host that says nothing gets the behaviour it
 * always got.
 *
 * Nothing here is trusted. Every requested value is clamped by
 * {@link #resolve} to the guarded bounds below, and the request is kept
 * alongside the effective value so the recording's sidecar can show both.
 */
final class HypxrCaptureRequest
{
	static final String EXTRA_MAX_WIDTH_PX = "hypxr-max-width-px";
	static final String EXTRA_FRAME_RATE = "hypxr-fps";
	static final String EXTRA_BIT_RATE_BPS = "hypxr-bitrate-bps";

	static final int UNSET = 0;

	// The guarded bounds. While this capture is encoding, the same XR2 is
	// decoding the WiVRn video stream and compositing it for the wearer, and
	// the wearer feels every millisecond the encoder steals. The maxima are
	// therefore a judder budget, not a codec limit:
	//
	//   width    3840 is the widest capture surface Meta's capture properties
	//            can produce (3840x1920 side-by-side stereo), so nothing above
	//            it can be anything but an upscale.
	//   fps      72 is the lowest Quest 3 display rate; a capture faster than
	//            the display cannot show anything the wearer saw.
	//   bitrate  40 Mbit/s is what the community 3D-capture guides set the
	//            headset's own capture bitrate to for 3840x1920 -- eight times
	//            Meta's documented 5 Mbit/s default -- and it is already a
	//            large share of the headset's write bandwidth.
	//
	// A build-time default is deliberately not clamped: it is a decision made
	// by whoever built the APK, not an untrusted value off the wire.
	static final int MAXIMUM_WIDTH_PX = 3840;
	static final int MINIMUM_WIDTH_PX = 256;
	static final int MAXIMUM_FRAME_RATE = 72;
	static final int MINIMUM_FRAME_RATE = 1;
	static final int MAXIMUM_BIT_RATE_BPS = 40_000_000;
	static final int MINIMUM_BIT_RATE_BPS = 100_000;

	static final HypxrCaptureRequest NONE = new HypxrCaptureRequest(UNSET, UNSET, UNSET);

	final int maxWidthPx;
	final int frameRate;
	final int bitRateBps;

	HypxrCaptureRequest(int maxWidthPx, int frameRate, int bitRateBps)
	{
		this.maxWidthPx = maxWidthPx;
		this.frameRate = frameRate;
		this.bitRateBps = bitRateBps;
	}

	boolean isEmpty()
	{
		return maxWidthPx == UNSET && frameRate == UNSET && bitRateBps == UNSET;
	}

	/** Combine the request with this build's defaults, clamping what came in. */
	HypxrCaptureSettings resolve(int defaultMaxWidthPx, int defaultFrameRate, int defaultBitRateBps)
	{
		List<String> clamps = new ArrayList<>();
		int width = resolveValue("max_width_px", maxWidthPx, defaultMaxWidthPx, MINIMUM_WIDTH_PX, MAXIMUM_WIDTH_PX, clamps);
		int rate = resolveValue("fps", frameRate, defaultFrameRate, MINIMUM_FRAME_RATE, MAXIMUM_FRAME_RATE, clamps);
		int bits = resolveValue("bit_rate_bps", bitRateBps, defaultBitRateBps, MINIMUM_BIT_RATE_BPS, MAXIMUM_BIT_RATE_BPS, clamps);
		return new HypxrCaptureSettings(width, rate, bits, this, clamps);
	}

	private static int resolveValue(String name, int requested, int fallback, int minimum, int maximum, List<String> clamps)
	{
		if (requested == UNSET)
			return fallback;
		int clamped = Math.min(Math.max(requested, minimum), maximum);
		if (clamped != requested)
			clamps.add(name + " " + requested + " -> " + clamped);
		return clamped;
	}

	@Override
	public String toString()
	{
		return "max_width_px=" + maxWidthPx + " fps=" + frameRate + " bit_rate_bps=" + bitRateBps;
	}
}
