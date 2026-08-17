package org.meumeu.wivrn;

/**
 * Android's lens pose, expressed the way OpenXR expresses poses.
 *
 * The offline compositor works in OpenXR conventions — right-handed, +X right,
 * +Y up, <b>−Z forward</b>, quaternion ordered (x, y, z, w) — and Camera2 does
 * not. Handing it Android's numbers under an OpenXR name would produce a
 * composite that is wrong by a half-turn and looks almost right, which is the
 * worst kind of wrong. So the conversion is explicit, written down, and tested.
 *
 * <h3>What Android gives us</h3>
 *
 * <ul>
 *   <li>{@code LENS_POSE_TRANSLATION} is the lens optical centre, in metres, in
 *       the <em>Android sensor coordinate frame</em>. That frame is right-handed
 *       with +X right, +Y up and +Z out of the front face toward the viewer —
 *       the same axis directions OpenXR uses. The translation therefore passes
 *       through unchanged.</li>
 *   <li>{@code LENS_POSE_ROTATION} is a quaternion (x, y, z, w) relating the
 *       sensor frame to a <em>camera-aligned</em> frame whose +Z runs along the
 *       optical axis — that is, forward. AOSP's own use of it maps a point into
 *       camera coordinates as {@code p' = R(q)ᵀ · (p − t)}, so {@code R(q)} is
 *       the camera's orientation expressed in the sensor frame: exactly the
 *       head→camera rotation we want, but in a +Z-forward convention.</li>
 * </ul>
 *
 * <h3>The conversion</h3>
 *
 * OpenXR's camera looks down −Z with +Y up; Android's looks down +Z. The two
 * differ by a half-turn about X, applied on the camera side:
 *
 * <pre>R_openxr = R(q) · Rx(180°)</pre>
 *
 * which in quaternions is {@code q ⊗ (1,0,0,0)}, i.e. the closed form
 * {@code (x, y, z, w) → (w, z, −y, −x)}.
 *
 * <h3>Why the raw values are recorded too</h3>
 *
 * Two links in that chain are documented rather than verified on a Quest: that
 * Horizon OS really reports its lens poses in the Android sensor frame (its
 * {@code LENS_POSE_REFERENCE} is not published anywhere), and that Meta's
 * "relative to the centre of the HMD" is the same origin OpenXR's VIEW space
 * uses. So a take records the converted pose <em>and</em> the untouched Android
 * arrays beside it. If the conversion is ever found to be wrong, old takes can
 * be re-derived instead of being thrown away.
 */
final class HypxrOpenXrPose
{
	/** The value of the header's "axes" field: what the converted pose is in. */
	static final String AXES = "openxr";

	private HypxrOpenXrPose()
	{
	}

	/**
	 * The lens position in OpenXR axes. The Android sensor frame already uses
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
	 */
	static float[] rotation(float[] androidRotation)
	{
		if (androidRotation == null || androidRotation.length < 4)
			return null;
		final float x = androidRotation[0];
		final float y = androidRotation[1];
		final float z = androidRotation[2];
		final float w = androidRotation[3];
		// q ⊗ (1,0,0,0): a half-turn about X, applied on the camera side.
		return new float[]{w, z, -y, -x};
	}

	/** The inverse of {@link #rotation}, so the conversion can be checked both ways. */
	static float[] toAndroidRotation(float[] openxrRotation)
	{
		if (openxrRotation == null || openxrRotation.length < 4)
			return null;
		final float x = openxrRotation[0];
		final float y = openxrRotation[1];
		final float z = openxrRotation[2];
		final float w = openxrRotation[3];
		// The inverse half-turn is the same half-turn: q ⊗ (1,0,0,0) again,
		// which maps (x,y,z,w) back by (w, z, -y, -x) composed twice = identity.
		return new float[]{-w, -z, y, x};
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
