package org.meumeu.wivrn;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * The JSON written next to a recording.
 *
 * It is the only forensic record of what the headset actually did, and the
 * characterization runs read it to decide whether Meta's capture properties
 * reached the MediaProjection path at all. So it reports every geometry the
 * recorder could see, not just the one it used: if the source really is
 * reshaped to 3840x1920 the numbers say so, and if only one of the display
 * APIs notices, the numbers say which one.
 */
final class HypxrRecorderSidecar
{
	static final int UNKNOWN = -1;

	String backend = "android-mediaprojection";
	String codec = "video/avc";

	/** Real size of the display MediaProjection mirrors, read when the recording started. */
	int sourceWidth;
	int sourceHeight;
	int densityDpi;
	/** The display's own mode, which need not match the metrics above. */
	int displayModeWidth = UNKNOWN;
	int displayModeHeight = UNKNOWN;
	double displayRefreshRateHz;
	/** What the window manager thinks the window bounds are, for the same reason. */
	int windowMetricsWidth = UNKNOWN;
	int windowMetricsHeight = UNKNOWN;

	/** Encoder format, and the virtual display mirrored into it. */
	int width;
	int height;
	int virtualDisplayWidth;
	int virtualDisplayHeight;

	HypxrCaptureSettings settings;
	/** Why the geometry is what it is, when something moved it. */
	final List<String> geometryNotes = new ArrayList<>();

	long samples;
	long elapsedMs;
	long firstSampleDelayMs;
	long lastSampleElapsedMs;
	long maximumGapMs;
	boolean watchdogTriggered;
	long virtualDisplayPauses;
	long virtualDisplayResumes;
	String stopReason = "user";
	String error;

	String render()
	{
		StringBuilder out = new StringBuilder(1024);
		out.append("{\n");
		string(out, "backend", backend);
		string(out, "codec", codec);
		number(out, "source_width", sourceWidth);
		number(out, "source_height", sourceHeight);
		aspect(out, "source_aspect", sourceWidth, sourceHeight);
		number(out, "density_dpi", densityDpi);
		number(out, "display_mode_width", displayModeWidth);
		number(out, "display_mode_height", displayModeHeight);
		out.append(String.format(Locale.ROOT, "  \"display_refresh_rate_hz\": %.3f,\n", displayRefreshRateHz));
		number(out, "window_metrics_width", windowMetricsWidth);
		number(out, "window_metrics_height", windowMetricsHeight);
		number(out, "width", width);
		number(out, "height", height);
		aspect(out, "capture_aspect", width, height);
		number(out, "virtual_display_width", virtualDisplayWidth);
		number(out, "virtual_display_height", virtualDisplayHeight);
		number(out, "requested_fps", settings == null ? 0 : settings.frameRate);
		number(out, "requested_bit_rate", settings == null ? 0 : settings.bitRateBps);
		captureTuning(out);
		strings(out, "geometry_notes", geometryNotes);
		number(out, "samples", samples);
		number(out, "elapsed_ms", elapsedMs);
		out.append(String.format(Locale.ROOT, "  \"measured_fps\": %.3f,\n", measuredFps()));
		number(out, "first_sample_delay_ms", firstSampleDelayMs);
		number(out, "last_sample_elapsed_ms", lastSampleElapsedMs);
		number(out, "maximum_sample_gap_ms", maximumGapMs);
		out.append("  \"watchdog_triggered\": ").append(watchdogTriggered).append(",\n");
		number(out, "virtual_display_pauses", virtualDisplayPauses);
		number(out, "virtual_display_resumes", virtualDisplayResumes);
		out.append("  \"audio\": false,\n");
		string(out, "stop_reason", stopReason);
		out.append("  \"error\": ").append(error == null ? "null" : "\"" + escape(error) + "\"").append("\n");
		out.append("}\n");
		return out.toString();
	}

	double measuredFps()
	{
		return elapsedMs <= 0 ? 0 : samples * 1000.0 / elapsedMs;
	}

	private void captureTuning(StringBuilder out)
	{
		HypxrCaptureSettings resolved = settings;
		HypxrCaptureRequest request = resolved == null ? HypxrCaptureRequest.NONE : resolved.request;
		out.append("  \"capture_tuning\": {\n");
		out.append("    \"source\": \"").append(resolved == null ? "unknown" : resolved.source()).append("\",\n");
		out.append("    \"requested_max_width_px\": ").append(request.maxWidthPx).append(",\n");
		out.append("    \"effective_max_width_px\": ").append(resolved == null ? 0 : resolved.maxWidthPx).append(",\n");
		out.append("    \"requested_fps\": ").append(request.frameRate).append(",\n");
		out.append("    \"effective_fps\": ").append(resolved == null ? 0 : resolved.frameRate).append(",\n");
		out.append("    \"requested_bit_rate_bps\": ").append(request.bitRateBps).append(",\n");
		out.append("    \"effective_bit_rate_bps\": ").append(resolved == null ? 0 : resolved.bitRateBps).append(",\n");
		out.append("    \"clamps\": ").append(array(resolved == null ? new ArrayList<>() : resolved.clamps)).append("\n");
		out.append("  },\n");
	}

	private static void string(StringBuilder out, String key, String value)
	{
		out.append("  \"").append(key).append("\": \"").append(escape(value == null ? "" : value)).append("\",\n");
	}

	private static void number(StringBuilder out, String key, long value)
	{
		out.append("  \"").append(key).append("\": ").append(value).append(",\n");
	}

	private static void aspect(StringBuilder out, String key, int width, int height)
	{
		double value = height <= 0 ? 0 : (double)width / height;
		out.append(String.format(Locale.ROOT, "  \"%s\": %.5f,\n", key, value));
	}

	private static void strings(StringBuilder out, String key, List<String> values)
	{
		out.append("  \"").append(key).append("\": ").append(array(values)).append(",\n");
	}

	private static String array(List<String> values)
	{
		StringBuilder out = new StringBuilder();
		out.append('[');
		for (int i = 0; i < values.size(); i++)
		{
			if (i > 0)
				out.append(", ");
			out.append('"').append(escape(values.get(i))).append('"');
		}
		out.append(']');
		return out.toString();
	}

	static String escape(String input)
	{
		return input.replace("\\", "\\\\").replace("\"", "\\\"").replace("\n", "\\n");
	}
}
