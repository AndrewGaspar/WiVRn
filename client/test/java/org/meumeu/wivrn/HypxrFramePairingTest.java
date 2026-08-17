package org.meumeu.wivrn;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;

import java.util.ArrayList;
import java.util.List;
import org.junit.Test;

/**
 * The invariant the offline compositor is built on: the n-th record without
 * {@code dropped} is the n-th frame of the video.
 *
 * Everything here is a way for that to stop being true -- an encoder that drops
 * a frame, a camera whose container timestamps are on another clock, a take
 * that ends with frames still queued -- checked against a model that counts the
 * video frames independently.
 */
public class HypxrFramePairingTest
{
	private static final long FRAME_NS = 33_333_333L;

	/** The rule, as the compositor applies it. */
	private static List<HypxrFramePairing.Record> undropped(List<HypxrFramePairing.Record> records)
	{
		List<HypxrFramePairing.Record> kept = new ArrayList<>();
		for (HypxrFramePairing.Record record: records)
		{
			if (!record.dropped)
				kept.add(record);
		}
		return kept;
	}

	private static void assertOrdinal(List<HypxrFramePairing.Record> records, int videoFrames)
	{
		List<HypxrFramePairing.Record> kept = undropped(records);
		assertEquals("one undropped record per video frame", videoFrames, kept.size());
		for (int i = 0; i < kept.size(); i++)
			assertEquals("the n-th undropped record is video frame n", i, kept.get(i).frameIndex);
	}

	@Test
	public void everyCaptureEncodedGivesOneRecordEach()
	{
		HypxrFramePairing pairing = new HypxrFramePairing(30);
		List<HypxrFramePairing.Record> records = new ArrayList<>();
		long sensor = 900_000_000_000L;
		for (int i = 0; i < 10; i++)
		{
			records.addAll(pairing.capture(sensor, 4_000_000L));
			records.addAll(pairing.encoded(sensor / 1000));
			sensor += FRAME_NS;
		}
		records.addAll(pairing.finish());

		assertOrdinal(records, 10);
		assertEquals(10, pairing.captures());
		assertEquals(10, pairing.frames());
		assertEquals(0, pairing.dropped());
		assertEquals(Long.valueOf(0), pairing.offsetNs());
		for (int i = 0; i < 10; i++)
			assertEquals(900_000_000_000L + i * FRAME_NS, undropped(records).get(i).deviceNs);
	}

	@Test
	public void aFrameTheEncoderNeverTookIsMarkedInPlace()
	{
		// Captures 3 and 4 never reach the video. The records for them still
		// exist, in capture order, carrying their sensor times -- and they are
		// skipped by the rule, so frame 3 of the video is capture 5.
		HypxrFramePairing pairing = new HypxrFramePairing(30);
		List<HypxrFramePairing.Record> records = new ArrayList<>();
		long base = 900_000_000_000L;
		for (int i = 0; i < 8; i++)
		{
			records.addAll(pairing.capture(base + i * FRAME_NS, 4_000_000L));
			if (i == 3 || i == 4)
				continue;
			records.addAll(pairing.encoded((base + i * FRAME_NS) / 1000));
		}
		records.addAll(pairing.finish());

		assertOrdinal(records, 6);
		assertEquals(2, pairing.dropped());
		assertEquals(6, pairing.frames());

		// The dropped records are where the captures were, not appended at the end
		assertTrue(records.get(3).dropped);
		assertTrue(records.get(4).dropped);
		assertEquals(3, records.get(3).captureIndex);
		assertEquals(4, records.get(4).captureIndex);

		// And the frame after them is the right capture
		assertEquals(base + 5 * FRAME_NS, undropped(records).get(3).deviceNs);
		assertEquals(5, undropped(records).get(3).captureIndex);
	}

	@Test
	public void aRebasedContainerTimestampChangesNothing()
	{
		// Android compensates the encoder's timebase for a REALTIME camera, so
		// the container's timestamps can be on a different clock entirely. The
		// offset is learned, not assumed, and the pairing is unaffected.
		final long rebase = -10_000_000_000L;
		HypxrFramePairing pairing = new HypxrFramePairing(30);
		List<HypxrFramePairing.Record> records = new ArrayList<>();
		long base = 900_000_000_000L;
		for (int i = 0; i < 6; i++)
		{
			records.addAll(pairing.capture(base + i * FRAME_NS, 4_000_000L));
			if (i == 2)
				continue;
			records.addAll(pairing.encoded((base + i * FRAME_NS + rebase) / 1000));
		}
		records.addAll(pairing.finish());

		assertOrdinal(records, 5);
		assertEquals(1, pairing.dropped());
		assertEquals(Long.valueOf(rebase), pairing.offsetNs());
		// t_device_ns stays the sensor time, never the container's
		assertEquals(base, undropped(records).get(0).deviceNs);
		assertEquals(base + 5 * FRAME_NS, undropped(records).get(4).deviceNs);
	}

	@Test
	public void capturesLeftOverWhenTheTakeEndsAreDropped()
	{
		HypxrFramePairing pairing = new HypxrFramePairing(30);
		List<HypxrFramePairing.Record> records = new ArrayList<>();
		long base = 900_000_000_000L;
		for (int i = 0; i < 4; i++)
			records.addAll(pairing.capture(base + i * FRAME_NS, 4_000_000L));
		records.addAll(pairing.encoded(base / 1000));
		records.addAll(pairing.finish());

		assertOrdinal(records, 1);
		assertEquals(3, pairing.dropped());
		assertEquals(4, pairing.captures());
	}

	@Test
	public void anEncodedFrameWithNoCaptureStillTakesItsOrdinal()
	{
		// A frame that is in the video has to be counted whatever happened to
		// its metadata: leaving it out would shift every later frame by one.
		HypxrFramePairing pairing = new HypxrFramePairing(30);
		List<HypxrFramePairing.Record> records = new ArrayList<>(pairing.encoded(900_000_000L));
		assertEquals(1, records.size());
		assertTrue(records.get(0).unmatched);
		assertEquals(0, records.get(0).frameIndex);
		assertEquals(-1, records.get(0).captureIndex);
		assertEquals(1, pairing.unmatched());

		records.addAll(pairing.capture(900_000_000_000L, 4_000_000L));
		records.addAll(pairing.encoded(900_000_000L));
		assertOrdinal(records, 2);
	}

	@Test
	public void aBacklogIsBoundedRatherThanGrowingForever()
	{
		// An encoder that stopped consuming must not make the queue a memory
		// leak; the old captures are what they are, which is dropped.
		HypxrFramePairing pairing = new HypxrFramePairing(30);
		List<HypxrFramePairing.Record> records = new ArrayList<>();
		for (int i = 0; i < 500; i++)
			records.addAll(pairing.capture(900_000_000_000L + i * FRAME_NS, 4_000_000L));
		assertTrue("old captures are retired as dropped", pairing.dropped() > 0);
		assertEquals(pairing.dropped(), records.size());
		for (HypxrFramePairing.Record record: records)
			assertTrue(record.dropped);
	}

	@Test
	public void noFrameMeansNoOffsetRatherThanAGuessedOne()
	{
		assertNull(new HypxrFramePairing(30).offsetNs());
	}

	@Test
	public void jitterWithinHalfAFrameStillPairs()
	{
		// Sensor and container timestamps do not have to agree exactly; they
		// have to agree well enough not to be confused with the next frame.
		HypxrFramePairing pairing = new HypxrFramePairing(30);
		List<HypxrFramePairing.Record> records = new ArrayList<>();
		long base = 900_000_000_000L;
		records.addAll(pairing.capture(base, 4_000_000L));
		records.addAll(pairing.encoded(base / 1000));
		for (int i = 1; i < 5; i++)
		{
			records.addAll(pairing.capture(base + i * FRAME_NS, 4_000_000L));
			records.addAll(pairing.encoded((base + i * FRAME_NS + 8_000_000L) / 1000));
		}
		records.addAll(pairing.finish());

		assertOrdinal(records, 5);
		assertEquals(0, pairing.dropped());
	}
}
