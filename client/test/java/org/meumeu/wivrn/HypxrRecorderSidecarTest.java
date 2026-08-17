package org.meumeu.wivrn;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

public class HypxrRecorderSidecarTest
{
	private static HypxrRecorderSidecar stereoRecording()
	{
		HypxrRecorderSidecar sidecar = new HypxrRecorderSidecar();
		sidecar.sourceWidth = 3840;
		sidecar.sourceHeight = 1920;
		sidecar.densityDpi = 320;
		sidecar.displayModeWidth = 3840;
		sidecar.displayModeHeight = 1920;
		sidecar.displayRefreshRateHz = 72.0;
		sidecar.windowMetricsWidth = 500;
		sidecar.windowMetricsHeight = 800;
		sidecar.width = 3840;
		sidecar.height = 1920;
		sidecar.virtualDisplayWidth = 3840;
		sidecar.virtualDisplayHeight = 1920;
		sidecar.settings = new HypxrCaptureRequest(7680, 60, 24000000).resolve(1920, 30, 8000000);
		sidecar.samples = 1200;
		sidecar.elapsedMs = 20000;
		sidecar.stopReason = "user";
		return sidecar;
	}

	@Test
	public void everyGeometryTheRecorderSawIsRecordedSeparately()
	{
		String json = stereoRecording().render();

		assertTrue(json.contains("\"source_width\": 3840,"));
		assertTrue(json.contains("\"source_height\": 1920,"));
		assertTrue(json.contains("\"source_aspect\": 2.00000,"));
		assertTrue(json.contains("\"density_dpi\": 320,"));
		assertTrue(json.contains("\"display_mode_width\": 3840,"));
		assertTrue(json.contains("\"display_mode_height\": 1920,"));
		assertTrue(json.contains("\"display_refresh_rate_hz\": 72.000,"));
		assertTrue(json.contains("\"window_metrics_width\": 500,"));
		assertTrue(json.contains("\"window_metrics_height\": 800,"));
		assertTrue(json.contains("\"virtual_display_width\": 3840,"));
		assertTrue(json.contains("\"virtual_display_height\": 1920,"));
		assertTrue(json.contains("\"capture_aspect\": 2.00000,"));
	}

	@Test
	public void whatWasAskedForAndWhatHappenedAreBothVisible()
	{
		String json = stereoRecording().render();

		assertTrue(json.contains("\"source\": \"control-channel\""));
		assertTrue(json.contains("\"requested_max_width_px\": 7680,"));
		assertTrue(json.contains("\"effective_max_width_px\": 3840,"));
		assertTrue(json.contains("\"requested_fps\": 60,"));
		assertTrue(json.contains("\"effective_fps\": 60,"));
		assertTrue(json.contains("\"requested_bit_rate_bps\": 24000000,"));
		assertTrue(json.contains("\"effective_bit_rate_bps\": 24000000,"));
		assertTrue(json.contains("\"clamps\": [\"max_width_px 7680 -> 3840\"]"));

		// The two keys the older sidecar already had keep their meaning: what
		// the encoder was asked for.
		assertTrue(json.contains("\"requested_fps\": 60,\n  \"requested_bit_rate\": 24000000,"));
	}

	@Test
	public void aRecordingThatAskedForNothingSaysSo()
	{
		HypxrRecorderSidecar sidecar = stereoRecording();
		sidecar.settings = HypxrCaptureRequest.NONE.resolve(1920, 30, 8000000);

		String json = sidecar.render();
		assertTrue(json.contains("\"source\": \"build-default\""));
		assertTrue(json.contains("\"requested_max_width_px\": 0,"));
		assertTrue(json.contains("\"effective_max_width_px\": 1920,"));
		assertTrue(json.contains("\"clamps\": []"));
	}

	@Test
	public void geometryDecisionsAreExplained()
	{
		HypxrRecorderSidecar sidecar = stereoRecording();
		sidecar.geometryNotes.add("source 3840x1920 captured as 1920x960");

		assertTrue(sidecar.render().contains("\"geometry_notes\": [\"source 3840x1920 captured as 1920x960\"]"));
	}

	@Test
	public void cadenceIsMeasuredRatherThanAssumed()
	{
		String json = stereoRecording().render();

		assertEquals(60.0, stereoRecording().measuredFps(), 0.001);
		assertTrue(json.contains("\"measured_fps\": 60.000,"));
		assertTrue(json.contains("\"samples\": 1200,"));
		assertTrue(json.contains("\"elapsed_ms\": 20000,"));
	}

	@Test
	public void aFailureIsQuotedAndAnAbsentOneIsNull()
	{
		assertTrue(stereoRecording().render().contains("\"error\": null"));

		HypxrRecorderSidecar failed = stereoRecording();
		failed.error = "java.io.IOException: \"encoder\" died\nhard";
		failed.stopReason = "watchdog-no-encoded-frame-progress";
		String json = failed.render();
		assertTrue(json.contains("\"stop_reason\": \"watchdog-no-encoded-frame-progress\","));
		assertTrue(json.contains("\"error\": \"java.io.IOException: \\\"encoder\\\" died\\nhard\""));
	}

	@Test
	public void aRecordingThatDiedBeforeSetupStillRenders()
	{
		String json = new HypxrRecorderSidecar().render();

		assertTrue(json.contains("\"source\": \"unknown\""));
		assertTrue(json.contains("\"source_aspect\": 0.00000,"));
		assertTrue(json.contains("\"measured_fps\": 0.000,"));
		assertTrue(json.startsWith("{\n"));
		assertTrue(json.endsWith("}\n"));
	}
}
