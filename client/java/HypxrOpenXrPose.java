package org.meumeu.wivrn;

/**
 * Android's lens pose, expressed the way OpenXR expresses poses.
 *
 * The offline compositor works in OpenXR conventions — right-handed, +X right,
 * +Y up, <b>−Z forward</b>, quaternion ordered (x, y, z, w) — and Camera2's
 * camera convention does not. Handing it Android's numbers under an OpenXR name
 * would produce a composite that is wrong by a half-turn and looks almost
 * right, which is the worst kind of wrong. So the conversion is explicit,
 * written down, and tested.
 *
 * <h3>What Android gives us</h3>
 *
 * <ul>
 *   <li>{@code LENS_POSE_TRANSLATION} is the lens optical centre, in metres, in
 *       the reference frame {@code LENS_POSE_REFERENCE} names. That frame is
 *       right-handed with +X right, +Y up and +Z out of the front face toward
 *       the viewer — the same axis directions OpenXR uses. The translation
 *       therefore passes through unchanged: no z-flip, no reordering.</li>
 *   <li>{@code LENS_POSE_ROTATION} is a quaternion (x, y, z, w) that AOSP
 *       defines as the rotation <em>from</em> the reference frame <em>to</em>
 *       the camera-aligned frame, applied as {@code p' = R(q) · p}: it takes a
 *       point written in the reference frame and rewrites it in the camera's
 *       own frame, whose +Z runs along the optical axis (forward) and whose +Y
 *       runs down the image. That is the <em>inverse</em> of the pose we want.
 *       A head→camera <em>pose</em> is the camera's orientation expressed in the
 *       head frame, which is {@code R(q)ᵀ} — the quaternion conjugate.</li>
 * </ul>
 *
 * <h3>The reference frame is the head</h3>
 *
 * On Horizon OS the passthrough cameras report {@code LENS_POSE_REFERENCE =
 * GYROSCOPE}, and the name is misleading: no IMU frame is involved. Meta's own
 * shipping sample (MRUK's {@code PassthroughCameraAccess}) composes these very
 * numbers straight onto the head node, and Meta's native documentation says the
 * pose is "relative to the center of the HMD". So {@code GYROSCOPE} here means
 * the head / centre-eye frame, which is the origin OpenXR's {@code VIEW} space
 * uses, and no extra IMU-to-head offset is needed. {@link
 * #referenceFrame(String)} is where that reading is written down, and the take
 * records it in the header so a compositor does not have to know this story.
 *
 * <h3>The conversion</h3>
 *
 * Two things have to happen, and doing only the second is the bug this class
 * was written wrong with:
 *
 * <ol>
 *   <li><b>Conjugate.</b> Android's quaternion maps points reference→camera;
 *       a pose is camera-in-reference, so it is the conjugate.</li>
 *   <li><b>Half-turn about X.</b> The Android camera frame looks down +Z with
 *       +Y down the image; OpenXR's looks down −Z with +Y up. The two differ by
 *       180° about their shared X axis, applied on the camera side.</li>
 * </ol>
 *
 * <pre>q_head_to_camera = conjugate(q_android) ⊗ Rx(180°)</pre>
 *
 * where {@code Rx(180°)} is the quaternion (x, y, z, w) = (1, 0, 0, 0).
 *
 * Skipping the conjugate mirrors the camera's pitch about the horizon: a Quest
 * 3's passthrough cameras cant <em>downward</em> by about 10.9°, and the
 * unconjugated form stored them canting upward by the same amount. It is a
 * plausible-looking number of the wrong sign, which is precisely the class of
 * error that survives review and dies in front of an audience.
 *
 * <h3>Why the raw values are recorded too</h3>
 *
 * A take records the converted pose <em>and</em> the untouched Android arrays
 * beside it, under {@code extrinsics_android_raw}. That is what made this fix
 * possible: the takes recorded before it can be re-derived instead of being
 * thrown away. Nothing in this class ever touches those raw arrays.
 */
final class HypxrOpenXrPose
{
	/** The value of the header's "axes" field: what the converted pose is in. */
	static final String AXES = "openxr";

	/**
	 * What the header's "reference_frame" says when the reference is the head.
	 * OpenXR's VIEW space shares this origin.
	 */
	static final String HEAD_FRAME = "head";

	/** Rx(180°) as (x, y, z, w): the Android-camera to OpenXR-camera half-turn. */
	private static final float[] HALF_TURN_ABOUT_X = {1, 0, 0, 0};

	private HypxrOpenXrPose()
	{
	}

	/**
	 * The lens position in OpenXR axes. The Android reference frame already uses
	 * them, so this is a copy — written as a function anyway, so that the one
	 * place the claim lives is the one place a test can contradict.
	 */
	static float[] translation(float[] androidTranslation)
	{
		if (androidTranslation == null || androidTranslation.length < 3)
			return null;
		return new float[]{androidTranslation[0], androidTranslation[1], androidTranslation[2]};
	}

	/**
	 * The lens orientation in OpenXR axes and OpenXR camera convention, as
	 * (x, y, z, w).
	 *
	 * @param androidRotation LENS_POSE_ROTATION as Android reports it, (x, y, z, w).
	 */
	static float[] rotation(float[] androidRotation)
	{
		if (androidRotation == null || androidRotation.length < 4)
			return null;
		// Android's quaternion rotates points reference->camera; a pose is the
		// other way round, hence the conjugate. Then the half-turn takes the
		// +Z-forward camera to OpenXR's -Z-forward one.
		return canonical(multiply(conjugate(androidRotation), HALF_TURN_ABOUT_X));
	}

	/** The inverse of {@link #rotation}, so the conversion can be checked both ways. */
	static float[] toAndroidRotation(float[] openxrRotation)
	{
		if (openxrRotation == null || openxrRotation.length < 4)
			return null;
		// Undo the half-turn (Rx(180°)⁻¹ = −Rx(180°), and a global sign is not a
		// different rotation), then undo the conjugate.
		return canonical(conjugate(multiply(openxrRotation, HALF_TURN_ABOUT_X)));
	}

	/**
	 * Which frame {@code LENS_POSE_REFERENCE} actually names on this platform,
	 * or null when we will not guess.
	 *
	 * Recorded in the header rather than left to the compositor because the
	 * Android constant's name does not survive contact with Horizon OS: see the
	 * class documentation. Anything other than {@code GYROSCOPE} is left
	 * unnamed on purpose — {@code PRIMARY_CAMERA} and {@code UNDEFINED} are
	 * origins this take has never seen and would be guessing about.
	 */
	static String referenceFrame(String lensPoseReference)
	{
		return "GYROSCOPE".equals(lensPoseReference) ? HEAD_FRAME : null;
	}

	/** The Hamilton product a ⊗ b, both (x, y, z, w). */
	static float[] multiply(float[] a, float[] b)
	{
		final float ax = a[0], ay = a[1], az = a[2], aw = a[3];
		final float bx = b[0], by = b[1], bz = b[2], bw = b[3];
		return new float[]{
			aw * bx + ax * bw + ay * bz - az * by,
			aw * by - ax * bz + ay * bw + az * bx,
			aw * bz + ax * by - ay * bx + az * bw,
			aw * bw - ax * bx - ay * by - az * bz,
		};
	}

	/** The conjugate, which for a unit quaternion is the inverse rotation. */
	static float[] conjugate(float[] q)
	{
		return new float[]{-q[0], -q[1], -q[2], q[3]};
	}

	/**
	 * The same rotation with w &ge; 0.
	 *
	 * q and −q are the same rotation, so this changes nothing geometrically. It
	 * is here so that a take's numbers are the short-arc representation every
	 * time, rather than flipping sign with the arithmetic that produced them:
	 * two takes of the same headset should compare byte for byte, and a reader
	 * who has never met the double cover should not have to.
	 *
	 * An exact w of 0 is a half-turn, whose two representations are equally
	 * short; it is left alone rather than given an arbitrary sign.
	 */
	static float[] canonical(float[] q)
	{
		if (q[3] >= 0)
			return q;
		return new float[]{-q[0], -q[1], -q[2], -q[3]};
	}

	/** Rotate a vector by a quaternion given as (x, y, z, w). Test support. */
	static float[] rotate(float[] q, float[] v)
	{
		final float x = q[0], y = q[1], z = q[2], w = q[3];
		// v' = v + 2w(q_v × v) + 2(q_v × (q_v × v))
		final float cx = y * v[2] - z * v[1];
		final float cy = z * v[0] - x * v[2];
		final float cz = x * v[1] - y * v[0];
		final float ccx = y * cz - z * cy;
		final float ccy = z * cx - x * cz;
		final float ccz = x * cy - y * cx;
		return new float[]{
			v[0] + 2 * (w * cx + ccx),
			v[1] + 2 * (w * cy + ccy),
			v[2] + 2 * (w * cz + ccz),
		};
	}
}
