package org.meumeu.wivrn;

import java.util.ArrayList;
import java.util.List;

/**
 * The take's camera record: one JSONL file whose first line is a header object
 * and whose every later line is one frame of one camera.
 *
 * JSONL and not JSON because the file is appended to for the whole length of a
 * take and has to survive the take being killed: a truncated JSONL loses its
 * last line, a truncated JSON loses everything.
 *
 * The per-frame timestamp is the raw Camera2 sensor timestamp, in whatever
 * domain the camera declares. The header says which domain that is and carries
 * the clock anchor that maps it onto the XrTime the client stamps its streamed
 * packets with, and each frame also carries the mapped value when the anchor
 * was available. Recording both is deliberate: the raw number is the evidence,
 * the mapped one is the convenience, and a later disagreement about the mapping
 * can be re-derived from old takes instead of invalidating them.
 */
final class HypxrCameraRecord
{
	private HypxrCameraRecord()
	{
	}

	static String header(String takeId,
	                     HypxrTakeSettings settings,
	                     HypxrCameraCalibration left,
	                     HypxrCameraCalibration right,
	                     String timestampSource,
	                     boolean timestampIsBoottime,
	                     HypxrClockAnchor anchor,
	                     int frameRate,
	                     String videoMime,
	                     int videoBitRateBps,
	                     String osVersion,
	                     String horizonOsVersion,
	                     List<String> notes)
	{
		StringBuilder out = new StringBuilder(2048);
		out.append('{');
		out.append("\"record\":\"hypxrtake-cameras\"");
		out.append(",\"record_version\":1");
		out.append(",\"take\":").append(HypxrJson.string(takeId));
		out.append(",\"intrinsics\":{");
		out.append("\"L\":").append(left == null ? "null" : left.render());
		out.append(",\"R\":").append(right == null ? "null" : right.render());
		out.append('}');
		out.append(",\"extrinsics_head_to_camera\":{");
		out.append("\"L\":").append(left == null ? "null" : left.renderExtrinsics());
		out.append(",\"R\":").append(right == null ? "null" : right.renderExtrinsics());
		out.append('}');
		out.append(",\"timestamp_source\":").append(HypxrJson.string(timestampSource));
		// Spelled out rather than left for a reader to infer from the name
		// above: this single boolean is what decides whether the anchor's
		// CLOCK_BOOTTIME or its CLOCK_MONOTONIC reading is the right one.
		out.append(",\"t_device_ns_domain\":").append(HypxrJson.string(timestampIsBoottime ? "CLOCK_BOOTTIME" : "CLOCK_MONOTONIC"));
		out.append(",\"clock_anchor\":").append(anchor == null ? HypxrClockAnchor.NONE.render() : anchor.render());
		out.append(",\"t_xr_ns_available\":").append(anchor != null && anchor.valid());
		out.append(",\"requested_camera_size\":[")
			.append(settings == null ? 0 : settings.cameraWidthPx).append(',')
			.append(settings == null ? 0 : settings.cameraHeightPx).append(']');
		out.append(",\"requested_camera_size_source\":").append(HypxrJson.string(settings == null ? "unknown" : settings.source()));
		out.append(",\"clamps\":").append(HypxrJson.strings(settings == null ? new ArrayList<>() : settings.clamps));
		out.append(",\"frame_rate\":").append(frameRate);
		out.append(",\"video_mime\":").append(HypxrJson.string(videoMime));
		out.append(",\"video_bit_rate_bps\":").append(videoBitRateBps);
		// How to join a line to a frame of the video, spelled out because the
		// answer is not the obvious one. Android rebases the presentation
		// timestamps of buffers that go straight from a REALTIME camera into a
		// video encoder, so the video's PTS equals the sensor timestamp only
		// when the camera reports its timestamps on CLOCK_MONOTONIC. The
		// authoritative record is this file, in capture order; PTS is the
		// cross-check.
		out.append(",\"video_pts_equals_t_device_ns\":").append(!timestampIsBoottime);
		out.append(",\"video_pts_note\":").append(HypxrJson.string(
			"frames are one line per capture, in order; Android compensates the encoder's timebase for a REALTIME camera, so PTS matches t_device_ns only for a CLOCK_MONOTONIC one"));
		out.append(",\"os_version\":").append(HypxrJson.string(osVersion));
		out.append(",\"horizon_os_version\":").append(HypxrJson.string(horizonOsVersion));
		out.append(",\"notes\":").append(HypxrJson.strings(notes == null ? new ArrayList<>() : notes));
		out.append("}\n");
		return out.toString();
	}

	static String frame(String eye, long deviceNs, long exposureNs, long frameIndex, Long xrNs)
	{
		StringBuilder out = new StringBuilder(96);
		out.append("{\"cam\":").append(HypxrJson.string(eye));
		out.append(",\"t_device_ns\":").append(deviceNs);
		out.append(",\"exposure_ns\":").append(exposureNs);
		out.append(",\"frame\":").append(frameIndex);
		if (xrNs != null)
			out.append(",\"t_xr_ns\":").append(xrNs.longValue());
		out.append("}\n");
		return out.toString();
	}
}
