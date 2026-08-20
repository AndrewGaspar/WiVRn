package org.meumeu.wivrn;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

/**
 * The axis conversion, checked by what it does to vectors rather than by
 * restating its own algebra, and pinned to numbers a real Quest 3 produced.
 *
 * A pose handed to the compositor under an OpenXR name has to be in OpenXR
 * conventions. Getting this wrong produces a composite that is plausible and
 * inverted, which is the failure nobody catches until the footage is being
 * watched — and it is exactly what happened: the first shipped conversion
 * dropped the conjugate of Android's quaternion and stored every camera pitch
 * mirrored about the horizon. {@link #theQuest3CamerasCantDownwardNotUpward()}
 * is the test that would have caught it.
 */
public class HypxrOpenXrPoseTest
{
	private static final float EPSILON = 1e-5f;

	/**
	 * Ground truth, copied out of the {@code extrinsics_android_raw} of a real
	 * take: hypxrtake-20260818-073840-643, a Quest 3 on Horizon OS.
	 * LENS_POSE_ROTATION as (x, y, z, w), exactly as Camera2 reported it.
	 */
	private static final float[] QUEST3_RAW_L = {-0.995504439f, -0.00107146974f, -0.00340147945f, 0.094647646f};
	private static final float[] QUEST3_RAW_R = {-0.995589018f, -0.0060858014f, 0.00218954217f, 0.0935982168f};

	/** LENS_POSE_TRANSLATION from the same take, in metres. */
	private static final float[] QUEST3_POS_L = {-0.0318111666f, -0.0168018863f, -0.0627938658f};
	private static final float[] QUEST3_POS_R = {0.0320443921f, -0.0170410294f, -0.0627779067f};

	/** What those rotations must convert to: head→camera, OpenXR axes, (x, y, z, w). */
	private static final float[] QUEST3_OPENXR_L = {-0.094647646f, -0.00340147945f, 0.00107146974f, 0.995504439f};
	private static final float[] QUEST3_OPENXR_R = {-0.0935982168f, 0.00218954217f, 0.0060858014f, 0.995589018f};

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

	private static void assertQuaternion(String what, float[] expected, float[] actual)
	{
		for (int i = 0; i < 4; i++)
			assertEquals(what + " component " + i, expected[i], actual[i], EPSILON);
	}

	/** The elevation of a direction in OpenXR axes, in degrees: up is positive. */
	private static double elevationDegrees(float[] direction)
	{
		double length = Math.sqrt(direction[0] * direction[0] + direction[1] * direction[1] + direction[2] * direction[2]);
		return Math.toDegrees(Math.asin(direction[1] / length));
	}

	/** Where the camera's optical axis points, in the head frame. */
	private static float[] opticalAxis(float[] androidRotation)
	{
		// An OpenXR camera looks down its own -Z; rotating that by the
		// head→camera pose gives the direction in the head frame.
		return HypxrOpenXrPose.rotate(HypxrOpenXrPose.rotation(androidRotation), new float[]{0, 0, -1});
	}

	@Test
	public void theQuest3GroundTruthConverts()
	{
		assertQuaternion("left", QUEST3_OPENXR_L, HypxrOpenXrPose.rotation(QUEST3_RAW_L));
		assertQuaternion("right", QUEST3_OPENXR_R, HypxrOpenXrPose.rotation(QUEST3_RAW_R));
	}

	/**
	 * The finding this fix exists for.
	 *
	 * A Quest 3's passthrough cameras are canted downward — they are placed
	 * high on the visor and aimed at where the hands are. Any conversion that
	 * reports them looking up is wrong, however plausible the magnitude.
	 */
	@Test
	public void theQuest3CamerasCantDownwardNotUpward()
	{
		double left = elevationDegrees(opticalAxis(QUEST3_RAW_L));
		double right = elevationDegrees(opticalAxis(QUEST3_RAW_R));

		assertTrue("left camera looks down, got " + left + " degrees", left < 0);
		assertTrue("right camera looks down, got " + right + " degrees", right < 0);
		assertEquals("left camera pitch", -10.86, left, 0.05);
		assertEquals("right camera pitch", -10.74, right, 0.05);
	}

	/**
	 * The specific defect, named so it cannot come back quietly.
	 *
	 * Composing the half-turn onto the raw quaternion without conjugating it
	 * first is the old code, character for character. It differs from the fix
	 * only in the sign of the pitch, which is why it survived a review.
	 */
	@Test
	public void skippingTheConjugateWouldMirrorThePitch()
	{
		float[] unconjugated = HypxrOpenXrPose.multiply(QUEST3_RAW_L, new float[]{1, 0, 0, 0});
		float[] wrongAxis = HypxrOpenXrPose.rotate(unconjugated, new float[]{0, 0, -1});
		float[] rightAxis = opticalAxis(QUEST3_RAW_L);

		assertTrue("the old math points up", elevationDegrees(wrongAxis) > 0);
		assertTrue("the fix points down", elevationDegrees(rightAxis) < 0);
		// Mirrored, not merely different: same magnitude, opposite sign.
		assertEquals(-elevationDegrees(wrongAxis), elevationDegrees(rightAxis), 1e-3);
	}

	/**
	 * The conversion only permutes and negates: no component is computed from
	 * two others, so a converted take carries the camera's own bits and not a
	 * rounded copy of them.
	 */
	@Test
	public void theConversionIsExactOnTheCamerasOwnBits()
	{
		for (float[] raw: new float[][]{QUEST3_RAW_L, QUEST3_RAW_R})
		{
			float[] converted = HypxrOpenXrPose.rotation(raw);
			for (int i = 0; i < 4; i++)
			{
				boolean found = false;
				for (int j = 0; j < 4; j++)
					found |= converted[i] == raw[j] || converted[i] == -raw[j];
				assertTrue("component " + i + " is exactly +/- an input component", found);
			}
		}
	}

	@Test
	public void aCameraLookingAlongAndroidsForwardLooksAlongOpenXrsForward()
	{
		// Android's camera-aligned frame looks down +Z; OpenXR's looks down -Z.
		// With no rotation between the reference frame and the camera, the
		// converted pose must turn OpenXR's forward into the direction the
		// camera really faces. (The conjugate of the identity is the identity,
		// so this case cannot distinguish the two conversions — the ground-truth
		// tests above are what do that.)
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
			QUEST3_RAW_L,
			QUEST3_RAW_R,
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
	public void aYawOfTheSensorIsAYawOfTheCameraTheOtherWay()
	{
		// Android's quaternion maps points head->camera, so a camera whose
		// LENS_POSE_ROTATION is a +30 degree yaw about the shared up axis is
		// itself yawed -30 degrees in the head frame. This is the sense the
		// missing conjugate had backwards, checked here on a rotation big
		// enough to see.
		float[] converted = HypxrOpenXrPose.rotation(quaternion(30, 0, 1, 0));
		float[] forward = HypxrOpenXrPose.rotate(converted, new float[]{0, 0, -1});
		assertVector("yawed forward", new float[]{-0.5f, 0, 0.8660254f}, forward);
	}

	@Test
	public void theTranslationIsNotTouched()
	{
		// The Android reference frame already uses OpenXR's axis directions:
		// no z-flip. This is the claim; here is where it can be contradicted.
		float[] android = new float[]{-0.032f, 0.011f, -0.021f};
		float[] converted = HypxrOpenXrPose.translation(android);
		assertVector("lens position", android, converted);
		assertTrue("a copy, not the same array", android != converted);
	}

	/**
	 * Why there is no z-flip, argued from where the lenses physically are.
	 *
	 * The take's own numbers put each lens about 3.2 cm out to its own side,
	 * 1.7 cm below the head origin and 6.3 cm along −Z. In OpenXR axes −Z is
	 * forward, so that is the front of the visor, which is where the cameras
	 * are. A z-flip would put them 6.3 cm behind the wearer's eyes.
	 */
	@Test
	public void theLensesSitOnTheFrontOfTheVisor()
	{
		float[] left = HypxrOpenXrPose.translation(QUEST3_POS_L);
		float[] right = HypxrOpenXrPose.translation(QUEST3_POS_R);

		assertTrue("left lens is left of centre", left[0] < 0);
		assertTrue("right lens is right of centre", right[0] > 0);
		assertEquals("the two are symmetric about the head", -left[0], right[0], 0.002f);
		assertTrue("left lens is in front of the head origin", left[2] < 0);
		assertTrue("right lens is in front of the head origin", right[2] < 0);
		assertEquals("about 6.3 cm forward", -0.063f, left[2], 0.005f);
	}

	/**
	 * The stored quaternion is the short-arc representation every time.
	 *
	 * q and -q are the same rotation, so this is presentation and not geometry
	 * — but a take whose sign depends on which side of the algebra a term
	 * landed on is a take nobody can diff against another.
	 */
	@Test
	public void theStoredQuaternionIsCanonical()
	{
		float[][] cases = {
			QUEST3_RAW_L,
			QUEST3_RAW_R,
			quaternion(200, 1, 0, 0),
			quaternion(-200, 0, 0, 1),
			quaternion(359, 0, 1, 0),
		};
		for (float[] raw: cases)
			assertTrue("w >= 0", HypxrOpenXrPose.rotation(raw)[3] >= 0);
	}

	@Test
	public void nothingInIsNothingOut()
	{
		assertNull(HypxrOpenXrPose.translation(null));
		assertNull(HypxrOpenXrPose.rotation(null));
		assertNull(HypxrOpenXrPose.translation(new float[]{1, 2}));
		assertNull(HypxrOpenXrPose.rotation(new float[]{1, 2, 3}));
	}

	/**
	 * GYROSCOPE is not a gyroscope.
	 *
	 * Horizon OS reports LENS_POSE_REFERENCE as GYROSCOPE for the passthrough
	 * cameras, and Meta's own shipping code composes those poses straight onto
	 * the head node — their native docs say "relative to the center of the
	 * HMD". So the origin is the head, which is OpenXR's VIEW origin, and no
	 * IMU-to-head offset belongs anywhere in the pipeline.
	 */
	@Test
	public void gyroscopeMeansTheHeadFrameOnHorizonOs()
	{
		assertEquals("head", HypxrOpenXrPose.referenceFrame("GYROSCOPE"));
		// Origins this take has never seen are not guessed at.
		assertNull(HypxrOpenXrPose.referenceFrame("PRIMARY_CAMERA"));
		assertNull(HypxrOpenXrPose.referenceFrame("UNDEFINED"));
		assertNull(HypxrOpenXrPose.referenceFrame(null));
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
		// What Android said, and what it means here, as two separate fields.
		assertTrue(openxr, openxr.contains("\"reference\":\"GYROSCOPE\""));
		assertTrue(openxr, openxr.contains("\"reference_frame\":\"head\""));

		// And the untouched Android values survive beside it: they are what let
		// the takes filmed with the mirrored conversion be repaired.
		String raw = calibration.renderAndroidExtrinsics();
		assertTrue(raw, raw.contains("\"axes\":\"android_sensor\""));
		assertTrue(raw, raw.contains("\"lens_pose_rotation\":[0,0,0,1]"));
		assertTrue(raw, raw.contains("\"lens_pose_reference\":\"GYROSCOPE\""));
	}

	/**
	 * The raw arrays are written exactly as Camera2 handed them over, including
	 * the sign convention the converted pose does not use. A take that quietly
	 * "helped" here would destroy the only repair path old bundles have.
	 */
	@Test
	public void theRawArraysAreNotConverted()
	{
		HypxrCameraCalibration calibration = new HypxrCameraCalibration("L", "50");
		calibration.poseTranslation = QUEST3_POS_L;
		calibration.poseRotation = QUEST3_RAW_L;
		calibration.poseReference = "GYROSCOPE";

		// Byte for byte what take hypxrtake-20260818-073840-643 recorded. The
		// fix must not have moved a digit of it.
		String raw = calibration.renderAndroidExtrinsics();
		assertTrue(raw, raw.contains("\"lens_pose_translation\":[-0.0318111666,-0.0168018863,-0.0627938658]"));
		assertTrue(raw, raw.contains("\"lens_pose_rotation\":[-0.995504439,-0.00107146974,-0.00340147945,0.094647646]"));

		// And the converted pose beside it is that same take's stored quat with
		// the pitch put the right way up: only the x component's sign moved.
		String openxr = calibration.renderExtrinsics();
		assertTrue(openxr, openxr.contains("\"pos\":[-0.0318111666,-0.0168018863,-0.0627938658]"));
		assertTrue(openxr, openxr.contains("\"quat\":[-0.094647646,-0.00340147945,0.00107146974,0.995504439]"));
	}
}
