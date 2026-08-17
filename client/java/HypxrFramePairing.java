package org.meumeu.wivrn;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.List;

/**
 * Which sensor frame each encoded video frame is.
 *
 * This is the join the offline compositor depends on, and it is not free.
 * Camera2 reports one capture result per exposure, but the buffers it hands to
 * the encoder's input surface travel through a queue: when the encoder falls
 * behind, a frame is captured and never encoded. So "the n-th line is the n-th
 * video frame" is only true if it is *made* true.
 *
 * The rule this class enforces, and the one the compositor consumes:
 *
 * <blockquote>
 * The n-th record for a camera that does <b>not</b> carry {@code "dropped":
 * true} is the n-th frame of that camera's video. Its {@code t_device_ns} is
 * the authoritative time; the container's presentation timestamp is recorded
 * beside it as evidence and is never the join key.
 * </blockquote>
 *
 * PTS is not the join key because it cannot be: Android rebases the timebase of
 * buffers going from a REALTIME camera into a video encoder, so a container
 * timestamp and a sensor timestamp need not even be on the same clock. What
 * they do share is a <em>constant</em> offset, and that is enough to tell a
 * frame that was dropped from one that was merely late. The offset is learned
 * from the first pair rather than assumed, which also means the take measures
 * the rebase instead of guessing whether it happened.
 *
 * The one assumption left, stated so that it can be argued with: the first
 * encoded frame is taken to be the first capture. With an offset that is not
 * yet known there is no way to prove it -- every pending capture is the same
 * unknown constant away from the frame -- but the queue between camera and
 * encoder starts empty, so the first buffer is consumed rather than dropped.
 * Frames go missing under sustained load, not at the start. If that ever turns
 * out to be wrong on a headset, every t_device_ns in the take is one frame
 * interval early and the recorded offset says so.
 *
 * Pure: no Android types, no clock of its own. Captures in, encoded frames in,
 * records out, in capture order.
 */
final class HypxrFramePairing
{
	/** One line of the camera record, before it is rendered. */
	static final class Record
	{
		final long deviceNs;
		final long exposureNs;
		final long captureIndex;
		/** Index in the camera's video, or -1 for a frame that never got there. */
		final long frameIndex;
		final long ptsUs;
		final boolean dropped;
		/** An encoded frame whose capture result never arrived. */
		final boolean unmatched;

		Record(long deviceNs, long exposureNs, long captureIndex, long frameIndex, long ptsUs,
		       boolean dropped, boolean unmatched)
		{
			this.deviceNs = deviceNs;
			this.exposureNs = exposureNs;
			this.captureIndex = captureIndex;
			this.frameIndex = frameIndex;
			this.ptsUs = ptsUs;
			this.dropped = dropped;
			this.unmatched = unmatched;
		}
	}

	private static final class Capture
	{
		final long deviceNs;
		final long exposureNs;
		final long index;

		Capture(long deviceNs, long exposureNs, long index)
		{
			this.deviceNs = deviceNs;
			this.exposureNs = exposureNs;
			this.index = index;
		}
	}

	/**
	 * How far a capture's time may sit from an encoded frame's and still be that
	 * frame. Half a frame interval is the widest value that cannot confuse two
	 * consecutive frames; the floor keeps a very high frame rate from making the
	 * window smaller than the jitter it has to absorb.
	 */
	private static final long MINIMUM_TOLERANCE_NS = 4_000_000L;

	/**
	 * A capture queue is a fixed cost against an encoder that is behind, not a
	 * backlog to grow without limit. Past this the oldest captures are declared
	 * dropped, which is what they are.
	 */
	private static final int MAXIMUM_PENDING = 240;

	private final ArrayDeque<Capture> pending = new ArrayDeque<>();
	private final long toleranceNs;

	private long captureCount;
	private long frameCount;
	private long droppedCount;
	private long unmatchedCount;
	private boolean offsetKnown;
	/** ptsNs - deviceNs for this camera, learned from the first pair. */
	private long offsetNs;

	HypxrFramePairing(int frameRate)
	{
		long interval = frameRate > 0 ? 1_000_000_000L / frameRate : 33_000_000L;
		this.toleranceNs = Math.max(interval / 2, MINIMUM_TOLERANCE_NS);
	}

	/** A capture result arrived. Called from the camera callback thread. */
	synchronized List<Record> capture(long deviceNs, long exposureNs)
	{
		List<Record> records = new ArrayList<>();
		pending.addLast(new Capture(deviceNs, exposureNs, captureCount++));
		while (pending.size() > MAXIMUM_PENDING)
			records.add(drop(pending.removeFirst()));
		return records;
	}

	/** An encoded frame came out. Called from that camera's drain thread. */
	synchronized List<Record> encoded(long ptsUs)
	{
		List<Record> records = new ArrayList<>();
		final long ptsNs = ptsUs * 1000L;

		if (!offsetKnown)
		{
			if (pending.isEmpty())
			{
				// Nothing to learn the offset from yet. Take the frame at its
				// own word rather than throwing it away.
				records.add(unmatched(ptsNs, ptsUs));
				return records;
			}
			offsetNs = ptsNs - pending.peekFirst().deviceNs;
			offsetKnown = true;
		}

		// Everything meaningfully older than this frame was captured and never
		// encoded. Saying so in place keeps capture order intact, and keeps the
		// ordinal rule true for the records that are left.
		while (!pending.isEmpty() && ptsNs - (pending.peekFirst().deviceNs + offsetNs) > toleranceNs)
			records.add(drop(pending.removeFirst()));

		if (pending.isEmpty() || Math.abs(ptsNs - (pending.peekFirst().deviceNs + offsetNs)) > toleranceNs)
		{
			records.add(unmatched(ptsNs, ptsUs));
			return records;
		}

		Capture capture = pending.removeFirst();
		records.add(new Record(capture.deviceNs, capture.exposureNs, capture.index, frameCount++, ptsUs, false, false));
		return records;
	}

	/**
	 * The take is over. Whatever is still queued was captured and never
	 * encoded, and is emitted as such rather than silently forgotten.
	 */
	synchronized List<Record> finish()
	{
		List<Record> records = new ArrayList<>();
		while (!pending.isEmpty())
			records.add(drop(pending.removeFirst()));
		return records;
	}

	synchronized long captures()
	{
		return captureCount;
	}

	synchronized long frames()
	{
		return frameCount;
	}

	synchronized long dropped()
	{
		return droppedCount;
	}

	synchronized long unmatched()
	{
		return unmatchedCount;
	}

	/** ptsNs - deviceNs, or null when no frame has been paired yet. */
	synchronized Long offsetNs()
	{
		return offsetKnown ? Long.valueOf(offsetNs) : null;
	}

	private Record drop(Capture capture)
	{
		++droppedCount;
		return new Record(capture.deviceNs, capture.exposureNs, capture.index, -1, -1, true, false);
	}

	private Record unmatched(long ptsNs, long ptsUs)
	{
		++unmatchedCount;
		// The frame exists in the video whatever happened to its metadata, so it
		// still takes an ordinal: dropping it here would shift every later frame.
		return new Record(offsetKnown ? ptsNs - offsetNs : ptsNs, -1, -1, frameCount++, ptsUs, false, true);
	}
}
