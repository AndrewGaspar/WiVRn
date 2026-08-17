package org.meumeu.wivrn;

import java.util.ArrayList;
import java.util.List;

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
 *       own order, [x, y, z, w].</li>
 *   <li>{@code poseReference} is LENS_POSE_REFERENCE verbatim. It names what
 *       the translation and rotation are relative to, and it is the one field
 *       that decides whether "head to camera" means what the compositor hopes
 *       it means. Recorded, not assumed.</li>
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
	/** What Meta's vendor metadata said, when it could be read. */
	String cameraSource;
	String position;

	int requestedWidth;
	int requestedHeight;
	int effectiveWidth;
	int effectiveHeight;

	final List<String> notes = new ArrayList<>();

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
		out.append(",\"requested_size\":[").append(requestedWidth).append(',').append(requestedHeight).append(']');
		out.append(",\"effective_size\":[").append(effectiveWidth).append(',').append(effectiveHeight).append(']');
		out.append(",\"notes\":").append(HypxrJson.strings(notes));
		out.append('}');
		return out.toString();
	}

	String renderExtrinsics()
	{
		return "{\"pos\":" + HypxrJson.floats(poseTranslation) +
			",\"quat\":" + HypxrJson.floats(poseRotation) +
			",\"quat_order\":\"xyzw\"" +
			",\"reference\":" + HypxrJson.string(poseReference) + "}";
	}

	private static String component(float[] values, int index)
	{
		if (values == null || index >= values.length)
			return "null";
		return HypxrJson.number(values[index]);
	}
}
