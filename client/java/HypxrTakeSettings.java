package org.meumeu.wivrn;

import java.util.Collections;
import java.util.List;

/** What a device-side take will ask of Camera2 and MediaCodec, and why. */
final class HypxrTakeSettings
{
	final boolean cameras;
	final boolean mic;
	/** The size asked of Camera2. What it grants is recorded separately. */
	final int cameraWidthPx;
	final int cameraHeightPx;
	final HypxrTakeRequest request;
	/** One line per value the host asked for and did not get, empty when none. */
	final List<String> clamps;

	HypxrTakeSettings(boolean cameras, boolean mic, int cameraWidthPx, int cameraHeightPx,
	                  HypxrTakeRequest request, List<String> clamps)
	{
		this.cameras = cameras;
		this.mic = mic;
		this.cameraWidthPx = cameraWidthPx;
		this.cameraHeightPx = cameraHeightPx;
		this.request = request;
		this.clamps = Collections.unmodifiableList(clamps);
	}

	boolean sizeFromControl()
	{
		return request.cameraWidthPx != HypxrTakeRequest.UNSET || request.cameraHeightPx != HypxrTakeRequest.UNSET;
	}

	String source()
	{
		return sizeFromControl() ? "control-channel" : "build-default";
	}

	@Override
	public String toString()
	{
		String description = "cameras=" + cameras + " mic=" + mic +
			" camera_size=" + cameraWidthPx + "x" + cameraHeightPx + " (" + source() + ")";
		if (clamps.isEmpty())
			return description;
		return description + " clamped: " + String.join("; ", clamps);
	}
}
