package org.meumeu.wivrn;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

public class HypxrCaptureRequestTest
{
	private static final int DEFAULT_WIDTH = 1920;
	private static final int DEFAULT_FPS = 30;
	private static final int DEFAULT_BIT_RATE = 8000000;

	@Test
	public void anAbsentRequestKeepsTheBuildDefaults()
	{
		HypxrCaptureSettings settings = HypxrCaptureRequest.NONE.resolve(DEFAULT_WIDTH, DEFAULT_FPS, DEFAULT_BIT_RATE);

		assertEquals(DEFAULT_WIDTH, settings.maxWidthPx);
		assertEquals(DEFAULT_FPS, settings.frameRate);
		assertEquals(DEFAULT_BIT_RATE, settings.bitRateBps);
		assertFalse(settings.fromControl());
		assertEquals("build-default", settings.source());
		assertTrue(settings.clamps.isEmpty());
	}

	@Test
	public void aPartialRequestOnlyReplacesWhatItAsksFor()
	{
		HypxrCaptureRequest request = new HypxrCaptureRequest(3840, HypxrCaptureRequest.UNSET, HypxrCaptureRequest.UNSET);
		HypxrCaptureSettings settings = request.resolve(DEFAULT_WIDTH, DEFAULT_FPS, DEFAULT_BIT_RATE);

		assertEquals(3840, settings.maxWidthPx);
		assertEquals(DEFAULT_FPS, settings.frameRate);
		assertEquals(DEFAULT_BIT_RATE, settings.bitRateBps);
		assertTrue(settings.fromControl());
		assertEquals("control-channel", settings.source());
		assertTrue(settings.clamps.isEmpty());
	}

	@Test
	public void requestsAboveTheGuardedBoundsAreClampedAndReported()
	{
		HypxrCaptureRequest request = new HypxrCaptureRequest(7680, 120, 200000000);
		HypxrCaptureSettings settings = request.resolve(DEFAULT_WIDTH, DEFAULT_FPS, DEFAULT_BIT_RATE);

		assertEquals(HypxrCaptureRequest.MAXIMUM_WIDTH_PX, settings.maxWidthPx);
		assertEquals(HypxrCaptureRequest.MAXIMUM_FRAME_RATE, settings.frameRate);
		assertEquals(HypxrCaptureRequest.MAXIMUM_BIT_RATE_BPS, settings.bitRateBps);
		assertEquals(3, settings.clamps.size());
		assertEquals("max_width_px 7680 -> 3840", settings.clamps.get(0));
		assertEquals("fps 120 -> 72", settings.clamps.get(1));
		assertEquals("bit_rate_bps 200000000 -> 40000000", settings.clamps.get(2));
	}

	@Test
	public void nonsenseValuesAreClampedUpwardsRatherThanUsedAsIs()
	{
		// A negative can only reach us from the ADB fallback path, and a
		// one-pixel capture would fail at the encoder instead of recording.
		HypxrCaptureSettings settings = new HypxrCaptureRequest(-1, 1, -1).resolve(DEFAULT_WIDTH, DEFAULT_FPS, DEFAULT_BIT_RATE);

		assertEquals(HypxrCaptureRequest.MINIMUM_WIDTH_PX, settings.maxWidthPx);
		assertEquals(1, settings.frameRate);
		assertEquals(HypxrCaptureRequest.MINIMUM_BIT_RATE_BPS, settings.bitRateBps);
		assertEquals(2, settings.clamps.size());
	}

	@Test
	public void aBuildDefaultOutsideTheBoundsIsLeftAlone()
	{
		// The bounds guard values that arrive over the wire. A default is a
		// decision someone made when they built the APK.
		HypxrCaptureSettings settings = HypxrCaptureRequest.NONE.resolve(4096, 90, 60000000);

		assertEquals(4096, settings.maxWidthPx);
		assertEquals(90, settings.frameRate);
		assertEquals(60000000, settings.bitRateBps);
		assertTrue(settings.clamps.isEmpty());
	}

	@Test
	public void requestsAtTheBoundsAreNotReportedAsClamped()
	{
		HypxrCaptureRequest request = new HypxrCaptureRequest(
			HypxrCaptureRequest.MAXIMUM_WIDTH_PX,
			HypxrCaptureRequest.MAXIMUM_FRAME_RATE,
			HypxrCaptureRequest.MAXIMUM_BIT_RATE_BPS);
		HypxrCaptureSettings settings = request.resolve(DEFAULT_WIDTH, DEFAULT_FPS, DEFAULT_BIT_RATE);

		assertEquals(HypxrCaptureRequest.MAXIMUM_WIDTH_PX, settings.maxWidthPx);
		assertTrue(settings.clamps.isEmpty());
	}
}
