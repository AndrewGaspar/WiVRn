package org.meumeu.wivrn;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

public class HypxrClockAnchorTest
{
	// A plausible reading: the device has been up for a while and has spent ten
	// seconds suspended, so CLOCK_BOOTTIME runs ten seconds ahead of
	// CLOCK_MONOTONIC. That gap is the whole reason the domain has to be
	// recorded rather than assumed.
	private static final long XR = 500_000_000_000L;
	private static final long MONOTONIC = 500_000_000_100L;
	private static final long BOOTTIME = 510_000_000_100L;

	private static final HypxrClockAnchor ANCHOR = new HypxrClockAnchor(XR, MONOTONIC, BOOTTIME);

	@Test
	public void aMonotonicCameraMapsThroughTheMonotonicReading()
	{
		long sensor = MONOTONIC + 33_000_000L;
		assertEquals(Long.valueOf(XR + 33_000_000L), ANCHOR.toXrTimeNs(sensor, false));
	}

	@Test
	public void aRealtimeCameraMapsThroughTheBoottimeReading()
	{
		long sensor = BOOTTIME + 33_000_000L;
		assertEquals(Long.valueOf(XR + 33_000_000L), ANCHOR.toXrTimeNs(sensor, true));
	}

	@Test
	public void usingTheWrongDomainIsOffByTheSuspendGap()
	{
		// Not a behaviour to rely on -- a demonstration that guessing the domain
		// is worth ten seconds of error on a headset that has been asleep.
		long sensor = BOOTTIME + 33_000_000L;
		long wrong = ANCHOR.toXrTimeNs(sensor, false);
		long right = ANCHOR.toXrTimeNs(sensor, true);
		assertEquals(BOOTTIME - MONOTONIC, wrong - right);
	}

	@Test
	public void anIncompleteAnchorConvertsNothing()
	{
		assertFalse(HypxrClockAnchor.NONE.valid());
		assertNull(HypxrClockAnchor.NONE.toXrTimeNs(123456789L, false));
		assertNull(new HypxrClockAnchor(XR, 0, BOOTTIME).toXrTimeNs(123456789L, false));
		assertNull(new HypxrClockAnchor(0, MONOTONIC, BOOTTIME).toXrTimeNs(123456789L, true));
		assertTrue(ANCHOR.valid());
	}

	@Test
	public void theRenderedAnchorCarriesAllThreeClocks()
	{
		String rendered = ANCHOR.render();
		assertEquals("{\"xr_time_ns\":" + XR +
			",\"monotonic_ns\":" + MONOTONIC +
			",\"boottime_ns\":" + BOOTTIME +
			",\"valid\":true}", rendered);
		assertTrue(HypxrClockAnchor.NONE.render().contains("\"valid\":false"));
	}
}
