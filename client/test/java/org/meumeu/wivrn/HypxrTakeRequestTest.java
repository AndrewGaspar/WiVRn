package org.meumeu.wivrn;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

public class HypxrTakeRequestTest
{
	private static final int DEFAULT_WIDTH = 1280;
	private static final int DEFAULT_HEIGHT = 960;

	@Test
	public void anEmptyRequestGetsTheBuildDefaults()
	{
		HypxrTakeSettings settings = new HypxrTakeRequest(true, true, 0, 0).resolve(DEFAULT_WIDTH, DEFAULT_HEIGHT);
		assertEquals(DEFAULT_WIDTH, settings.cameraWidthPx);
		assertEquals(DEFAULT_HEIGHT, settings.cameraHeightPx);
		assertTrue(settings.clamps.isEmpty());
		assertEquals("build-default", settings.source());
		assertFalse(settings.sizeFromControl());
	}

	@Test
	public void aRequestedSizeIsUsedAndReported()
	{
		HypxrTakeRequest request = new HypxrTakeRequest(true, false, 640, 480);
		HypxrTakeSettings settings = request.resolve(DEFAULT_WIDTH, DEFAULT_HEIGHT);
		assertEquals(640, settings.cameraWidthPx);
		assertEquals(480, settings.cameraHeightPx);
		assertTrue(settings.clamps.isEmpty());
		assertEquals("control-channel", settings.source());
		assertTrue(settings.cameras);
		assertFalse(settings.mic);
		assertEquals(request, settings.request);
	}

	@Test
	public void anAbsurdSizeIsClampedAndTheClampIsRecorded()
	{
		HypxrTakeSettings settings = new HypxrTakeRequest(true, false, 100000, 1).resolve(DEFAULT_WIDTH, DEFAULT_HEIGHT);
		assertEquals(HypxrTakeRequest.MAXIMUM_CAMERA_EDGE_PX, settings.cameraWidthPx);
		assertEquals(HypxrTakeRequest.MINIMUM_CAMERA_EDGE_PX, settings.cameraHeightPx);
		assertEquals(2, settings.clamps.size());
		assertTrue(settings.clamps.get(0).contains("camera_width_px 100000 ->"));
		assertTrue(settings.clamps.get(1).contains("camera_height_px 1 ->"));
	}

	@Test
	public void halfASizeIsNotASize()
	{
		HypxrTakeSettings settings = new HypxrTakeRequest(true, false, 640, 0).resolve(DEFAULT_WIDTH, DEFAULT_HEIGHT);
		assertEquals(DEFAULT_WIDTH, settings.cameraWidthPx);
		assertEquals(DEFAULT_HEIGHT, settings.cameraHeightPx);
		assertTrue(settings.clamps.get(settings.clamps.size() - 1).contains("needs both axes"));
	}

	@Test
	public void anEmptyRequestIsRecognisable()
	{
		assertTrue(HypxrTakeRequest.NONE.isEmpty());
		assertFalse(new HypxrTakeRequest(false, true, 0, 0).isEmpty());
		assertFalse(new HypxrTakeRequest(false, false, 640, 480).isEmpty());
	}

	@Test
	public void clampsAreNotModifiableAfterResolving()
	{
		HypxrTakeSettings settings = new HypxrTakeRequest(true, false, 100000, 100000).resolve(DEFAULT_WIDTH, DEFAULT_HEIGHT);
		try
		{
			settings.clamps.add("nope");
			throw new AssertionError("the record of what was clamped must not be editable");
		}
		catch (UnsupportedOperationException expected)
		{
		}
	}
}
