package org.meumeu.wivrn;

import java.util.ArrayList;
import java.util.Comparator;
import java.util.List;

/**
 * Which Camera2 camera is the left passthrough camera and which is the right.
 *
 * Meta answers this with two vendor metadata keys on CameraCharacteristics,
 * {@code com.meta.extra_metadata.camera_source} (0 = passthrough) and
 * {@code com.meta.extra_metadata.position} (0 = left, 1 = right). When they can
 * be read they are the answer and there is nothing to infer.
 *
 * They cannot always be read: a vendor tag is a string looked up at runtime, an
 * OS that does not publish it returns null, and a take that gave up there would
 * record nothing on a device whose cameras are otherwise perfectly available.
 * So there are two fallbacks, in order of how much they assume, and every one
 * of them leaves a note in the chosen camera's calibration record. A note in
 * the take is how the offline compositor -- and the person watching the result
 * -- finds out that "L" was a guess.
 *
 * Pure: candidates in, a choice out. The Camera2 enumeration that produces the
 * candidates lives in the service.
 */
final class HypxrPassthroughCameras
{
	/** Meta's vendor metadata keys, as documented for Passthrough Camera Access. */
	static final String KEY_CAMERA_SOURCE = "com.meta.extra_metadata.camera_source";
	static final String KEY_POSITION = "com.meta.extra_metadata.position";

	static final int SOURCE_PASSTHROUGH = 0;
	static final int POSITION_LEFT = 0;
	static final int POSITION_RIGHT = 1;

	static final class Candidate
	{
		final String id;
		/** com.meta.extra_metadata.camera_source, null when unreadable. */
		final Integer cameraSource;
		/** com.meta.extra_metadata.position, null when unreadable. */
		final Integer position;
		/** LENS_POSE_TRANSLATION x, null when the camera does not report a pose. */
		final Float poseX;

		Candidate(String id, Integer cameraSource, Integer position, Float poseX)
		{
			this.id = id;
			this.cameraSource = cameraSource;
			this.position = position;
			this.poseX = poseX;
		}
	}

	static final class Selection
	{
		final Candidate left;
		final Candidate right;
		/** How the sides were decided; empty when Meta's metadata said so outright. */
		final List<String> notes;

		Selection(Candidate left, Candidate right, List<String> notes)
		{
			this.left = left;
			this.right = right;
			this.notes = notes;
		}

		boolean any()
		{
			return left != null || right != null;
		}

		boolean both()
		{
			return left != null && right != null;
		}
	}

	private HypxrPassthroughCameras()
	{
	}

	static Selection select(List<Candidate> candidates)
	{
		List<String> notes = new ArrayList<>();
		if (candidates == null || candidates.isEmpty())
		{
			notes.add("no camera reported a passthrough source");
			return new Selection(null, null, notes);
		}

		// 1. Meta said so.
		Candidate left = byPosition(candidates, POSITION_LEFT);
		Candidate right = byPosition(candidates, POSITION_RIGHT);
		if (left != null && right != null)
			return new Selection(left, right, notes);

		List<Candidate> passthrough = new ArrayList<>();
		for (Candidate candidate: candidates)
		{
			if (candidate.cameraSource == null || candidate.cameraSource == SOURCE_PASSTHROUGH)
				passthrough.add(candidate);
		}
		if (passthrough.size() < 2)
		{
			// One camera is still worth recording -- half a stereo pair beats
			// nothing -- but say which half is missing and why.
			notes.add("only " + passthrough.size() + " passthrough camera(s) available");
			if (left != null || right != null)
				return new Selection(left, right, notes);
			if (passthrough.size() == 1)
			{
				notes.add("single camera assigned to L without position metadata; verify before trusting the side");
				return new Selection(passthrough.get(0), null, notes);
			}
			return new Selection(null, null, notes);
		}

		// 2. The lens poses disagree about x, so the sides are at least ordered.
		List<Candidate> posed = new ArrayList<>();
		for (Candidate candidate: passthrough)
		{
			if (candidate.poseX != null && !candidate.poseX.isNaN())
				posed.add(candidate);
		}
		if (posed.size() >= 2)
		{
			posed.sort(Comparator.comparing(candidate -> candidate.poseX));
			if (!posed.get(0).poseX.equals(posed.get(posed.size() - 1).poseX))
			{
				notes.add("sides inferred from LENS_POSE_TRANSLATION x (smaller x taken as left), not from " +
					KEY_POSITION + "; verify on hardware");
				return new Selection(posed.get(0), posed.get(posed.size() - 1), notes);
			}
		}

		// 3. Nothing distinguishes them but their ids. Record both anyway and
		// say plainly that the sides may be swapped: a swapped stereo pair is
		// recoverable in post, an unrecorded one is not.
		List<Candidate> ordered = new ArrayList<>(passthrough);
		ordered.sort(Comparator.comparing(candidate -> candidate.id));
		notes.add("sides assigned by camera id order; neither " + KEY_POSITION +
			" nor a lens pose distinguished them, so L and R may be swapped");
		return new Selection(ordered.get(0), ordered.get(1), notes);
	}

	private static Candidate byPosition(List<Candidate> candidates, int position)
	{
		for (Candidate candidate: candidates)
		{
			if (candidate.position != null && candidate.position == position &&
			    (candidate.cameraSource == null || candidate.cameraSource == SOURCE_PASSTHROUGH))
				return candidate;
		}
		return null;
	}

	/** The size to ask Camera2 for: the largest offered size that fits the request. */
	static int[] chooseSize(List<int[]> offered, int requestedWidth, int requestedHeight, List<String> notes)
	{
		if (offered == null || offered.isEmpty())
		{
			notes.add("camera offered no sizes for the encoder surface; using the request unchanged");
			return new int[]{requestedWidth, requestedHeight};
		}

		int[] best = null;
		for (int[] size: offered)
		{
			if (size[0] > requestedWidth || size[1] > requestedHeight)
				continue;
			if (best == null || (long)size[0] * size[1] > (long)best[0] * best[1])
				best = size;
		}
		if (best != null)
		{
			if (best[0] != requestedWidth || best[1] != requestedHeight)
				notes.add("requested " + requestedWidth + "x" + requestedHeight + "; camera offered " +
					best[0] + "x" + best[1]);
			return best;
		}

		// Everything on offer is larger than what was asked for. Take the
		// smallest of them rather than nothing, and say so: the request was a
		// budget, and exceeding it knowingly is better than a take with no
		// cameras in it.
		int[] smallest = offered.get(0);
		for (int[] size: offered)
		{
			if ((long)size[0] * size[1] < (long)smallest[0] * smallest[1])
				smallest = size;
		}
		notes.add("requested " + requestedWidth + "x" + requestedHeight +
			" is below every size the camera offers; using " + smallest[0] + "x" + smallest[1]);
		return smallest;
	}
}
