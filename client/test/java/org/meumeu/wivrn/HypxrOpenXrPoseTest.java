package org.meumeu.wivrn;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

/**
 * The axis conversion, checked by what it does to vectors rather than by
 * restating its own algebra.
 *
 * A pose handed to the compositor under an OpenXR name has to be in OpenXR
 * conventions. Getting this wrong by a half-turn produces a composite that is
 * plausible and inverted, which is the failure nobody catches until the footage
 * is being watched.
 */
public class HypxrOpenXrPoseTest
{
	private static final float EPSILON = 1e-5f;

	private static float[] quaternion(float angleDegrees, float ax, float ay, float az)
	{
		double half = Math.toRadians(angleDegrees) / 2;
		float s = (float)Math.sin(half);
		return new float[]{ax * s, ay * s, az * s, (float)Math.cos(half)};
	}

	private static void assertVector(String what, float[] expected, float[] actual)
	{
		assertEquals(what + " x", expected[0], actual[0], EPSILON);
		assertEquals(what + " y", expected[1], actual[1], EPSILON);
		assertEquals(what + " z", expected[2], actual[2], EPSILON);
	}

	@Test
	public void aCameraLookingAlongAndroidsForwardLooksAlongOpenXrsForward()
	{
		// Android's camera-aligned frame looks down +Z; OpenXR's looks down -Z.
		// With no rotation between the sensor and the camera, the converted pose
		// must turn OpenXR's forward into the direction the camera really faces.
		float[] identity = new float[]{0, 0, 0, 1};
		float[] converted = HypxrOpenXrPose.rotation(identity);

		float[] openxrForward = new float[]{0, 0, -1};
		float[] cameraDirection = HypxrOpenXrPose.rotate(converted, openxrForward);
		assertVector("camera forward", new float[]{0, 0, 1}, cameraDirection);

		// And up stays up in sign terms: the half-turn is about X, so OpenXR's
		// +Y maps to the Android camera frame's -Y (its short side runs down).
		assertVector("camera up", new float[]{0, -1, 0}, HypxrOpenXrPose.rotate(converted, new float[]{0, 1, 0}));
		assertVector("camera right", new float[]{1, 0, 0}, HypxrOpenXrPose.rotate(converted, new float[]{1, 0, 0}));
	}

	@Test
	public void aKnownRotationRoundTrips()
	{
		float[][] cases = {
			quaternion(0, 1, 0, 0),
			quaternion(90, 1, 0, 0),
			quaternion(-30, 0, 1, 0),
			quaternion(180, 0, 0, 1),
			quaternion(37, 0.5773503f, 0.5773503f, 0.5773503f),
		};
		for (float[] original: cases)
		{
			float[] back = HypxrOpenXrPose.toAndroidRotation(HypxrOpenXrPose.rotation(original));
			for (int i = 0; i < 4; i++)
				assertEquals("component " + i, original[i], back[i], EPSILON);
		}
	}

	@Test
	public void theConversionIsARigidRotation()
	{
		// A conversion that is not unit-norm would scale the world.
		float[] q = HypxrOpenXrPose.rotation(quaternion(52, 0, 1, 0));
		float norm = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
		assertEquals(1.0f, norm, EPSILON);

		float[] v = new float[]{0.3f, -0.7f, 0.2f};
		float[] rotated = HypxrOpenXrPose.rotate(q, v);
		double before = Math.sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
		double after = Math.sqrt(rotated[0] * rotated[0] + rotated[1] * rotated[1] + rotated[2] * rotated[2]);
		assertEquals(before, after, EPSILON);
	}

	@Test
	public void aYawOfTheSensorIsAYawOfTheCamera()
	{
		// A camera yawed 30 degrees about the shared up axis must still be yawed
		// 30 degrees after conversion: the half-turn is about X and commutes
		// with nothing, so this is a real check and not a tautology.
		float[] converted = HypxrOpenXrPose.rotation(quaternion(30, 0, 1, 0));
		float[] forward = HypxrOpenXrPose.rotate(converted, new float[]{0, 0, -1});
		// Android forward (0,0,1) yawed +30 about Y is (sin30, 0, cos30)
		assertVector("yawed forward", new float[]{0.5f, 0, 0.8660254f}, forward);
	}

	@Test
	public void theTranslationIsNotTouched()
	{
		// The Android sensor frame already uses OpenXR's axis directions. This
		// is the claim; here is where it can be contradicted.
		float[] android = new float[]{-0.032f, 0.011f, -0.021f};
		float[] converted = HypxrOpenXrPose.translation(android);
		assertVector("lens position", android, converted);
		assertTrue("a copy, not the same array", android != converted);
	}

	@Test
	public void nothingInIsNothingOut()
	{
		assertNull(HypxrOpenXrPose.translation(null));
		assertNull(HypxrOpenXrPose.rotation(null));
		assertNull(HypxrOpenXrPose.translation(new float[]{1, 2}));
		assertNull(HypxrOpenXrPose.rotation(new float[]{1, 2, 3}));
	}

	@Test
	public void theRecordNamesTheConventionItIsIn()
	{
		HypxrCameraCalibration calibration = new HypxrCameraCalibration("L", "50");
		calibration.poseTranslation = new float[]{-0.032f, 0, 0};
		calibration.poseRotation = new float[]{0, 0, 0, 1};
		calibration.poseReference = "GYROSCOPE";

		String openxr = calibration.renderExtrinsics();
		assertTrue(openxr, openxr.contains("\"axes\":\"openxr\""));
		assertTrue(openxr, openxr.contains("\"quat\":[1,0,0,0]"));
		assertTrue(openxr, openxr.contains("\"pos\":[-0.032"));

		// And the untouched Android values survive beside it, so a conversion
		// that turns out to be wrong does not take the take with it.
		String raw = calibration.renderAndroidExtrinsics();
		assertTrue(raw, raw.contains("\"axes\":\"android_sensor\""));
		assertTrue(raw, raw.contains("\"lens_pose_rotation\":[0,0,0,1]"));
		assertTrue(raw, raw.contains("\"lens_pose_reference\":\"GYROSCOPE\""));
	}
}
