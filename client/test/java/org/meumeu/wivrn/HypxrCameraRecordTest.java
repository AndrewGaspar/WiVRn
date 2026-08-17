package org.meumeu.wivrn;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import java.util.Arrays;
import org.junit.Test;

public class HypxrCameraRecordTest
{
	private static HypxrCameraCalibration calibration(String eye)
	{
		HypxrCameraCalibration value = new HypxrCameraCalibration(eye, "cam" + eye);
		value.intrinsics = new float[]{613.5f, 613.5f, 640.0f, 480.0f, 0.0f};
		value.distortion = new float[]{0.1f, -0.02f, 0.001f, 0.0f, 0.0f};
		value.distortionModel = "brown_conrady_lens_distortion";
		value.poseTranslation = new float[]{-0.032f, 0.0f, 0.0f};
		value.poseRotation = new float[]{0.0f, 0.0f, 0.0f, 1.0f};
		value.poseReference = "GYROSCOPE";
		value.preCorrectionActiveArray = new int[]{0, 0, 1280, 960};
		value.activeArray = new int[]{0, 0, 1280, 960};
		value.sensorOrientation = 0;
		value.cameraSource = "0";
		value.position = eye.equals("L") ? "0" : "1";
		value.requestedWidth = 1280;
		value.requestedHeight = 960;
		value.effectiveWidth = 1280;
		value.effectiveHeight = 960;
		return value;
	}

	private static String header(String timestampSource, boolean boottime, HypxrClockAnchor anchor,
	                             HypxrCameraCalibration left, HypxrCameraCalibration right)
	{
		HypxrTakeSettings settings = new HypxrTakeRequest(true, true, 1280, 960).resolve(1280, 960);
		return HypxrCameraRecord.header("hypxrtake-20260817-101112-004", settings, left, right,
			timestampSource, boottime, anchor, 30, "video/avc", 10000000,
			"14 (SQ3A.220605.009.A1, sdk 34)", "83.0.0.123", "org.meumeu.wivrn.local (pid 1234)", Long.valueOf(0),
			"{\"L\":{\"captured\":10,\"encoded\":10,\"dropped\":0,\"unmatched\":0}}",
			Arrays.asList("a note"));
	}

	@Test
	public void theHeaderIsOneLineAndCarriesTheContract()
	{
		HypxrClockAnchor anchor = new HypxrClockAnchor(500_000_000_000L, 500_000_000_100L, 510_000_000_100L);
		String line = header("REALTIME", true, anchor, calibration("L"), calibration("R"));

		assertTrue(line.endsWith("\n"));
		assertEquals(1, line.chars().filter(c -> c == '\n').count());

		// Everything an offline compositor cannot work without
		assertTrue(line.contains("\"take\":\"hypxrtake-20260817-101112-004\""));
		assertTrue(line.contains("\"intrinsics\":{\"L\":{"));
		assertTrue(line.contains("\"extrinsics_head_to_camera\":{\"L\":{"));
		assertTrue(line.contains("\"timestamp_source\":\"REALTIME\""));
		assertTrue(line.contains("\"t_device_ns_domain\":\"CLOCK_BOOTTIME\""));
		assertTrue(line.contains("\"clock_anchor\":{\"xr_time_ns\":500000000000"));
		assertTrue(line.contains("\"t_xr_ns_available\":true"));
		assertTrue(line.contains("\"os_version\":\"14 (SQ3A.220605.009.A1, sdk 34)\""));
		assertTrue(line.contains("\"horizon_os_version\":\"83.0.0.123\""));
		// The process that opened the cameras: the difference between the run
		// that failed and the one that should not.
		assertTrue(line, line.contains("\"capture_process\":\"org.meumeu.wivrn.local (pid 1234)\""));
		assertTrue(line.contains("\"quat_order\":\"xyzw\""));
		assertTrue(line.contains("\"reference\":\"GYROSCOPE\""));
		assertTrue(line.contains("\"pre_correction_active_array\":[0,0,1280,960]"));
		assertTrue(line.contains("\"notes\":[\"a note\"]"));
		assertTrue(line, line.contains("\"fx\":613.5,"));
		assertTrue(line, line.contains("\"skew\":0,"));

		// Android rebases the encoder's timebase for a REALTIME camera, so the
		// video's PTS is not the sensor timestamp in that case, and the header
		// has to say which case this is.
		assertTrue(line.contains("\"video_pts_equals_t_device_ns\":false"));
	}

	@Test
	public void aMonotonicCameraSaysItsPtsCanBeTrusted()
	{
		String line = header("UNKNOWN", false, HypxrClockAnchor.NONE, calibration("L"), calibration("R"));
		assertTrue(line.contains("\"t_device_ns_domain\":\"CLOCK_MONOTONIC\""));
		assertTrue(line.contains("\"video_pts_equals_t_device_ns\":true"));
		assertTrue(line.contains("\"t_xr_ns_available\":false"));
	}

	@Test
	public void aMissingCameraIsWrittenAsNullRatherThanInvented()
	{
		String line = header("unavailable", false, HypxrClockAnchor.NONE, calibration("L"), null);
		assertTrue(line.contains("\"R\":null"));
		assertFalse(line.contains("\"L\":null"));
	}

	@Test
	public void aFrameLineIsOneJsonObjectPerCapture()
	{
		HypxrFramePairing pairing = new HypxrFramePairing(30);
		pairing.capture(123456789012345L, 4000000L);
		HypxrFramePairing.Record record = pairing.encoded(123456789012L).get(0);
		String line = HypxrCameraRecord.frame("L", record, Long.valueOf(99L));
		assertEquals("{\"cam\":\"L\",\"t_device_ns\":123456789012345,\"exposure_ns\":4000000," +
			"\"frame\":0,\"capture\":0,\"pts_us\":123456789012,\"t_xr_ns\":99}\n", line);
	}

	@Test
	public void aDroppedFrameCarriesNoFrameIndex()
	{
		// The whole ordinal rule rests on this: a record with "dropped" has no
		// video frame, so it is not one of the n counted by the compositor.
		HypxrFramePairing pairing = new HypxrFramePairing(30);
		pairing.capture(1_000_000_000L, 4000000L);
		String line = HypxrCameraRecord.frame("R", pairing.finish().get(0), null);
		assertEquals("{\"cam\":\"R\",\"t_device_ns\":1000000000,\"exposure_ns\":4000000," +
			"\"dropped\":true,\"capture\":0}\n", line);
	}

	@Test
	public void theHeaderStatesTheAlignmentRule()
	{
		String line = header("UNKNOWN", false, HypxrClockAnchor.NONE, calibration("L"), calibration("R"));
		assertTrue(line, line.contains("\"frame_alignment\":\"ordinal\""));
		assertTrue(line, line.contains("without \\\"dropped\\\":true is the n-th frame"));
		assertTrue(line, line.contains("\"video_pts_offset_ns\":0"));
		assertTrue(line, line.contains("\"frame_counts\":{\"L\":{\"captured\":10"));
	}
}
