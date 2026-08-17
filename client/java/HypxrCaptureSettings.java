package org.meumeu.wivrn;

import java.util.Collections;
import java.util.List;

/** What the recorder will actually ask of MediaCodec, and why. */
final class HypxrCaptureSettings
{
	final int maxWidthPx;
	final int frameRate;
	final int bitRateBps;
	final HypxrCaptureRequest request;
	/** One line per value the host asked for and did not get, empty when none. */
	final List<String> clamps;

	HypxrCaptureSettings(int maxWidthPx, int frameRate, int bitRateBps, HypxrCaptureRequest request, List<String> clamps)
	{
		this.maxWidthPx = maxWidthPx;
		this.frameRate = frameRate;
		this.bitRateBps = bitRateBps;
		this.request = request;
		this.clamps = Collections.unmodifiableList(clamps);
	}

	boolean fromControl()
	{
		return !request.isEmpty();
	}

	String source()
	{
		return fromControl() ? "control-channel" : "build-default";
	}

	@Override
	public String toString()
	{
		String description = "max_width_px=" + maxWidthPx + " fps=" + frameRate + " bit_rate_bps=" + bitRateBps + " (" + source() + ")";
		if (clamps.isEmpty())
			return description;
		return description + " clamped: " + String.join("; ", clamps);
	}
}
