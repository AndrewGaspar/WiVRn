package org.meumeu.wivrn;

import java.util.List;
import java.util.concurrent.CopyOnWriteArrayList;

/**
 * Everything Camera2 will say about one passthrough camera, kept exactly as it
 * said it.
 *
 * The offline compositor needs this to place a recorded pixel in the same
 * coordinate system as the host's recorded overlay poses, so nothing here is
 * normalised, re-ordered or converted on the way out. In particular:
 *
 * <ul>
 *   <li>{@code intrinsics} is Android's LENS_INTRINSIC_CALIBRATION in its own
 *       order, [fx, fy, cx, cy, s]. Its units are pixels of
 *       SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE -- the pre-correction
 *       array, not the plain active array, which is why that rectangle is
 *       recorded beside it. A frame captured at a smaller size needs those
 *       numbers scaled, and the compositor can only do that if it knows both.</li>
 *   <li>{@code poseRotation} is Android's LENS_POSE_ROTATION quaternion in its
 *       own order, [x, y, z, w]. Note that Android's quaternion maps points
 *       <em>into</em> the camera frame, so it is the inverse of a head→camera
 *       pose; {@link HypxrOpenXrPose} is where that is undone.</li>
 *   <li>{@code poseReference} is LENS_POSE_REFERENCE verbatim. It names what
 *       the translation and rotation are relative to, and it is the one field
 *       that decides whether "head to camera" means what the compositor hopes
 *       it means. Recorded, not assumed. On Horizon OS it reads
 *       {@code GYROSCOPE}, which despite the name is the head / centre-eye
 *       frame — see {@link HypxrOpenXrPose#referenceFrame(String)}.</li>
 * </ul>
 *
 * Any field the OS declines to report stays null and is written as JSON null,
 * because a take that silently substituted a plausible number would be worse
 * than one that admits the number is missing.
 */
final class HypxrCameraCalibration
{
	/** "L" or "R", as used in the file names. */
	final String eye;
	/** The Camera2 camera id, so a run can be reproduced. */
	final String cameraId;

	float[] intrinsics;
	float[] distortion;
	String distortionModel;
	float[] poseTranslation;
	float[] poseRotation;
	String poseReference;
	/** SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE: the intrinsics' own frame. */
	int[] preCorrectionActiveArray;
	/** SENSOR_INFO_ACTIVE_ARRAY_SIZE, recorded because the two can differ. */
	int[] activeArray;
	int sensorOrientation = HypxrRecorderSidecar.UNKNOWN;
	/**
	 * SENSOR_ROLLING_SHUTTER_SKEW: how long the sensor takes to read out a
	 * frame, in nanoseconds, or -1 when the camera does not report it. It is a
	 * capture result rather than a characteristic, so it is taken from the
	 * first frame that carries one. v1 does nothing with it; rolling-shutter
	 * correction cannot be done at all without it, and a take that did not
	 * record it can never be corrected later.
	 */
	long rollingShutterSkewNs = -1;
	/** What Meta's vendor metadata said, when it could be read. */
	String cameraSource;
	String position;

	/**
	 * Every size the camera offered for an encoder surface, as "WxH".
	 *
	 * Recorded because "we asked for 1280x960 and the active array is
	 * 1280x1280" was a live suspect after the first attended run, and nobody
	 * could check it from the take: the list the camera actually published was
	 * nowhere in the file.
	 */
	String offeredSizes;

	int requestedWidth;
	int requestedHeight;
	int effectiveWidth;
	int effectiveHeight;

	// Written by the camera thread and this camera's drain thread while the
	// finish thread may already be rendering the header from it.
	final List<String> notes = new CopyOnWriteArrayList<>();

	HypxrCameraCalibration(String eye, String cameraId)
	{
		this.eye = eye;
		this.cameraId = cameraId;
	}

	String render()
	{
		StringBuilder out = new StringBuilder(512);
		out.append('{');
		out.append("\"camera_id\":").append(HypxrJson.string(cameraId));
		out.append(",\"camera_source\":").append(HypxrJson.string(cameraSource));
		out.append(",\"position\":").append(HypxrJson.string(position));
		out.append(",\"fx\":").append(component(intrinsics, 0));
		out.append(",\"fy\":").append(component(intrinsics, 1));
		out.append(",\"cx\":").append(component(intrinsics, 2));
		out.append(",\"cy\":").append(component(intrinsics, 3));
		out.append(",\"skew\":").append(component(intrinsics, 4));
		out.append(",\"intrinsics\":").append(HypxrJson.floats(intrinsics));
		out.append(",\"distortion\":").append(HypxrJson.floats(distortion));
		out.append(",\"distortion_model\":").append(HypxrJson.string(distortionModel));
		out.append(",\"pre_correction_active_array\":").append(HypxrJson.ints(preCorrectionActiveArray));
		out.append(",\"active_array\":").append(HypxrJson.ints(activeArray));
		out.append(",\"sensor_orientation\":").append(sensorOrientation);
		out.append(",\"rolling_shutter_skew_ns\":").append(rollingShutterSkewNs);
		out.append(",\"offered_sizes\":").append(HypxrJson.string(offeredSizes));
		out.append(",\"requested_size\":[").append(requestedWidth).append(',').append(requestedHeight).append(']');
		out.append(",\"effective_size\":[").append(effectiveWidth).append(',').append(effectiveHeight).append(']');
		out.append(",\"notes\":").append(HypxrJson.strings(notes));
		out.append('}');
		return out.toString();
	}

	/**
	 * The head-to-camera pose in OpenXR axes, which is what the offline
	 * compositor works in. The conversion and the reasons it is not a no-op are
	 * in {@link HypxrOpenXrPose}.
	 *
	 * {@code reference} is Android's constant verbatim; {@code reference_frame}
	 * is what that constant actually names on this platform. They are separate
	 * fields because the first is evidence and the second is a reading of it,
	 * and a compositor should be able to see which is which.
	 */
	String renderExtrinsics()
	{
		return "{\"pos\":" + HypxrJson.floats(HypxrOpenXrPose.translation(poseTranslation)) +
			",\"quat\":" + HypxrJson.floats(HypxrOpenXrPose.rotation(poseRotation)) +
			",\"quat_order\":\"xyzw\"" +
			",\"axes\":" + HypxrJson.string(HypxrOpenXrPose.AXES) +
			",\"reference\":" + HypxrJson.string(poseReference) +
			",\"reference_frame\":" + HypxrJson.string(HypxrOpenXrPose.referenceFrame(poseReference)) + "}";
	}

	/**
	 * What Camera2 actually said, untouched.
	 *
	 * This is the field that earned its keep. The conversion beside it shipped
	 * with a missing conjugate, which mirrored every stored camera pitch about
	 * the horizon; because these arrays were written verbatim, the takes made
	 * with the broken conversion can be repaired from their own files instead
	 * of being refilmed. Nothing may ever normalise, reorder or "fix" what is
	 * rendered here.
	 */
	String renderAndroidExtrinsics()
	{
		return "{\"lens_pose_translation\":" + HypxrJson.floats(poseTranslation) +
			",\"lens_pose_rotation\":" + HypxrJson.floats(poseRotation) +
			",\"quat_order\":\"xyzw\"" +
			",\"axes\":\"android_sensor\"" +
			",\"lens_pose_reference\":" + HypxrJson.string(poseReference) + "}";
	}

	private static String component(float[] values, int index)
	{
		if (values == null || index >= values.length)
			return "null";
		return HypxrJson.number(values[index]);
	}
}
