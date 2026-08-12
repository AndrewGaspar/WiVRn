package org.meumeu.wivrn;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

public class HypxrRecorderProgressTest
{
	@Test
	public void detectsMissingFirstFrame()
	{
		HypxrRecorderProgress progress = new HypxrRecorderProgress();
		progress.start(1000);
		assertFalse(progress.stalled(8999, 8000));
		assertTrue(progress.stalled(9000, 8000));
		assertEquals(-1, progress.firstSampleDelayMs());
	}

	@Test
	public void samplesRefreshWatchdogAndRecordTiming()
	{
		HypxrRecorderProgress progress = new HypxrRecorderProgress();
		progress.start(1000);
		progress.sample(1250);
		progress.sample(1300);
		progress.sample(1500);

		assertEquals(3, progress.sampleCount());
		assertEquals(250, progress.firstSampleDelayMs());
		assertEquals(500, progress.lastSampleElapsedMs());
		assertEquals(200, progress.maximumGapMs());
		assertFalse(progress.stalled(9499, 8000));
		assertTrue(progress.stalled(9500, 8000));
	}
}
