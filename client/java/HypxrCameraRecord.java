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
	                     String captureProcess,
	                     Long ptsOffsetNs,
	                     String frameCounts,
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
		// The convention the poses above are in, named at the top level because
		// a compositor should not have to look inside a camera to find out.
		out.append(",\"axes\":").append(HypxrJson.string(HypxrOpenXrPose.AXES));
		out.append(",\"extrinsics_android_raw\":{");
		out.append("\"L\":").append(left == null ? "null" : left.renderAndroidExtrinsics());
		out.append(",\"R\":").append(right == null ? "null" : right.renderAndroidExtrinsics());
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
		// How to join a line to a frame of the video, stated rather than left to
		// be inferred, because getting it wrong shifts a whole take by a frame
		// and nothing downstream would notice.
		out.append(",\"frame_alignment\":\"ordinal\"");
		out.append(",\"frame_alignment_rule\":").append(HypxrJson.string(
			"the n-th record for a cam without \"dropped\":true is the n-th frame of that cam's video; t_device_ns is authoritative and pts_us is evidence, never the join key"));
		// Android rebases the presentation timestamps of buffers that go
		// straight from a REALTIME camera into a video encoder, so PTS and the
		// sensor timestamp need not share a clock. The take measures the offset
		// from its first paired frame rather than assuming there is none.
		out.append(",\"video_pts_equals_t_device_ns\":").append(!timestampIsBoottime);
		out.append(",\"video_pts_offset_ns\":").append(ptsOffsetNs == null ? "null" : ptsOffsetNs.toString());
		out.append(",\"frame_counts\":").append(frameCounts == null ? "null" : frameCounts);
		out.append(",\"os_version\":").append(HypxrJson.string(osVersion));
		out.append(",\"horizon_os_version\":").append(HypxrJson.string(horizonOsVersion));
		// Which process opened the cameras. The first attended run failed
		// because it was not the one holding the immersive session, and a take
		// that records the answer settles that question from the file.
		out.append(",\"capture_process\":").append(HypxrJson.string(captureProcess));
		out.append(",\"notes\":").append(HypxrJson.strings(notes == null ? new ArrayList<>() : notes));
		out.append("}\n");
		return out.toString();
	}

	/**
	 * One line per captured frame, in capture order.
	 *
	 * A record with {@code "dropped": true} was captured and never reached the
	 * video; it carries no {@code "frame"}, and the compositor skips it. What is
	 * left is the ordinal rule: the n-th record for a camera without
	 * {@code "dropped"} is the n-th frame of that camera's video.
	 */
	static String frame(String eye, HypxrFramePairing.Record record, Long xrNs)
	{
		StringBuilder out = new StringBuilder(128);
		out.append("{\"cam\":").append(HypxrJson.string(eye));
		out.append(",\"t_device_ns\":").append(record.deviceNs);
		out.append(",\"exposure_ns\":").append(record.exposureNs);
		if (record.dropped)
			out.append(",\"dropped\":true");
		else
			out.append(",\"frame\":").append(record.frameIndex);
		if (record.captureIndex >= 0)
			out.append(",\"capture\":").append(record.captureIndex);
		// Evidence, never the join key: Android rebases the timebase of buffers
		// going from a REALTIME camera straight into an encoder, so this and
		// t_device_ns need not be on the same clock at all.
		if (record.ptsUs >= 0)
			out.append(",\"pts_us\":").append(record.ptsUs);
		if (record.unmatched)
			out.append(",\"unmatched\":true");
		if (xrNs != null)
			out.append(",\"t_xr_ns\":").append(xrNs.longValue());
		out.append("}\n");
		return out.toString();
	}
}
