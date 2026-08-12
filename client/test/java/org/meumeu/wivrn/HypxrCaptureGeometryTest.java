package org.meumeu.wivrn;

import static org.junit.Assert.assertEquals;

import org.junit.Test;

public class HypxrCaptureGeometryTest
{
	@Test
	public void questCaptureIsDownscaledWithoutChangingAspectRatioMaterially()
	{
		HypxrCaptureGeometry geometry = HypxrCaptureGeometry.fitWidth(4128, 2208, 1920);
		assertEquals(1920, geometry.width);
		assertEquals(1026, geometry.height);
	}

	@Test
	public void smallerCaptureIsNotUpscaled()
	{
		HypxrCaptureGeometry geometry = HypxrCaptureGeometry.fitWidth(1280, 720, 1920);
		assertEquals(1280, geometry.width);
		assertEquals(720, geometry.height);
	}

	@Test(expected = IllegalArgumentException.class)
	public void invalidSourceIsRejected()
	{
		HypxrCaptureGeometry.fitWidth(0, 2208, 1920);
	}
}
