package org.meumeu.wivrn;

import java.util.ArrayList;
import java.util.List;

/**
 * What the host asked a device-side take to record, exactly as it arrived.
 *
 * A camera size of {@link #UNSET} means the host asked for nothing and the
 * value the APK was built with is used, so a host that says nothing gets a
 * conservative default rather than whatever the OS happens to offer as its
 * maximum.
 *
 * Nothing here is trusted. {@link #resolve} clamps every requested value to the
 * guarded bounds below and keeps the request beside the effective value, so the
 * take's JSONL header can show both. The OS gets the last word after that: it
 * only offers a fixed set of passthrough camera sizes, and the take picks the
 * closest one that does not exceed what is asked for.
 */
final class HypxrTakeRequest
{
	static final String EXTRA_CAMERAS = "hypxr-take-cameras";
	static final String EXTRA_MIC = "hypxr-take-mic";
	static final String EXTRA_CAMERA_WIDTH = "hypxr-take-camera-width";
	static final String EXTRA_CAMERA_HEIGHT = "hypxr-take-camera-height";

	static final int UNSET = 0;

	// The guarded bounds. Two passthrough cameras encoding while the same XR2
	// decodes and composites the WiVRn stream is the whole budget question, so
	// these are a judder budget rather than a codec limit:
	//
	//   edge     1280 is the largest edge Meta's Passthrough Camera Access
	//            offers on any Horizon OS release to date (1280x960 from v74,
	//            1280x1280 from v83), so nothing larger can be anything but an
	//            upscale of a camera frame.
	//   minimum  64 keeps a request from asking for a size no encoder aligns.
	//
	// A build-time default is deliberately not clamped: it is a decision made
	// by whoever built the APK, not an untrusted value off the wire.
	static final int MINIMUM_CAMERA_EDGE_PX = 64;
	static final int MAXIMUM_CAMERA_EDGE_PX = 1280;

	static final HypxrTakeRequest NONE = new HypxrTakeRequest(false, false, UNSET, UNSET);

	final boolean cameras;
	final boolean mic;
	final int cameraWidthPx;
	final int cameraHeightPx;

	HypxrTakeRequest(boolean cameras, boolean mic, int cameraWidthPx, int cameraHeightPx)
	{
		this.cameras = cameras;
		this.mic = mic;
		this.cameraWidthPx = cameraWidthPx;
		this.cameraHeightPx = cameraHeightPx;
	}

	boolean isEmpty()
	{
		return !cameras && !mic && cameraWidthPx == UNSET && cameraHeightPx == UNSET;
	}

	/** Combine the request with this build's defaults, clamping what came in. */
	HypxrTakeSettings resolve(int defaultWidthPx, int defaultHeightPx)
	{
		List<String> clamps = new ArrayList<>();
		int width = resolveValue("camera_width_px", cameraWidthPx, defaultWidthPx, clamps);
		int height = resolveValue("camera_height_px", cameraHeightPx, defaultHeightPx, clamps);

		// Half a size is not a size. A host that names only one axis would
		// otherwise get a shape nobody asked for, silently.
		if ((cameraWidthPx == UNSET) != (cameraHeightPx == UNSET))
		{
			clamps.add("camera size needs both axes; using the built-in " + defaultWidthPx + "x" + defaultHeightPx);
			width = defaultWidthPx;
			height = defaultHeightPx;
		}

		return new HypxrTakeSettings(cameras, mic, width, height, this, clamps);
	}

	private static int resolveValue(String name, int requested, int fallback, List<String> clamps)
	{
		if (requested == UNSET)
			return fallback;
		int clamped = Math.min(Math.max(requested, MINIMUM_CAMERA_EDGE_PX), MAXIMUM_CAMERA_EDGE_PX);
		if (clamped != requested)
			clamps.add(name + " " + requested + " -> " + clamped);
		return clamped;
	}

	@Override
	public String toString()
	{
		return "cameras=" + cameras + " mic=" + mic + " camera_size=" + cameraWidthPx + "x" + cameraHeightPx;
	}
}
