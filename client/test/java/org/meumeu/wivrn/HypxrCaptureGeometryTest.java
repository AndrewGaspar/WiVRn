package org.meumeu.wivrn;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;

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

	@Test
	public void aStereoSourceIsCapturedWholeWhenTheCapAllowsIt()
	{
		// The side-by-side surface Meta's capture properties can produce. Both
		// eyes must survive: half of it is a monoscopic recording.
		HypxrCaptureGeometry geometry = HypxrCaptureGeometry.fitWidth(3840, 1920, 3840);
		assertEquals(3840, geometry.width);
		assertEquals(1920, geometry.height);
	}

	@Test
	public void aStereoSourceKeepsItsTwoToOneShapeWhenItIsScaledDown()
	{
		HypxrCaptureGeometry geometry = HypxrCaptureGeometry.fitWidth(3840, 1920, 1920);
		assertEquals(1920, geometry.width);
		assertEquals(960, geometry.height);
	}

	@Test
	public void aPortraitSourceKeepsItsShape()
	{
		// What the system actually handed the recorder before any arming.
		HypxrCaptureGeometry geometry = HypxrCaptureGeometry.fitWidth(500, 800, 1920);
		assertEquals(500, geometry.width);
		assertEquals(800, geometry.height);
	}

	@Test
	public void encoderAlignmentIsSatisfiedByRoundingDown()
	{
		HypxrCaptureGeometry geometry = HypxrCaptureGeometry.fit(3840, 1920, 3000, 0, 16, 16);
		assertEquals(0, geometry.width % 16);
		assertEquals(0, geometry.height % 16);
		assertTrue(geometry.width <= 3000);
		assertEquals(2992, geometry.width);
		assertEquals(1488, geometry.height);
	}

	@Test
	public void anEncoderHeightLimitShrinksTheWidthToMatch()
	{
		HypxrCaptureGeometry geometry = HypxrCaptureGeometry.fit(3840, 1920, 3840, 1080, 2, 2);
		assertEquals(1080, geometry.height);
		assertEquals(2160, geometry.width);
	}

	@Test
	public void aTallSourceUnderAHeightLimitIsNotUpscaledInWidth()
	{
		HypxrCaptureGeometry geometry = HypxrCaptureGeometry.fit(500, 800, 1920, 400, 2, 2);
		assertEquals(400, geometry.height);
		assertEquals(250, geometry.width);
	}

	@Test(expected = IllegalArgumentException.class)
	public void anImpossibleAlignmentIsRejected()
	{
		HypxrCaptureGeometry.fit(3840, 1920, 3840, 0, 0, 2);
	}
}
