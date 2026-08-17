/*
 * WiVRn VR streaming
 * Copyright (C) 2026  Andrew Gaspar <andrew.gaspar@outlook.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "hypxr_take_bundle.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

namespace
{
// 9 significant digits round-trips binary32 exactly. A pose that is not finite
// cannot be written as JSON at all, and a bundle that will not parse is worse
// than a frame whose pose reads as the origin, so it degrades to zero.
std::string f(float v)
{
	if (not std::isfinite(v))
		v = 0;
	return std::format("{:.9g}", v);
}

std::string vec3(const std::array<float, 3> & v)
{
	return std::format("[{},{},{}]", f(v[0]), f(v[1]), f(v[2]));
}

std::string quat(const std::array<float, 4> & q)
{
	return std::format("[{},{},{},{}]", f(q[0]), f(q[1]), f(q[2]), f(q[3]));
}

std::string pose_json(const wivrn::take_pose & p)
{
	return std::format(R"({{"pos":{},"quat":{}}})", vec3(p.pos), quat(p.quat));
}

bool digits(std::string_view & s, size_t count)
{
	if (s.size() < count)
		return false;
	for (size_t i = 0; i < count; ++i)
	{
		if (s[i] < '0' or s[i] > '9')
			return false;
	}
	s.remove_prefix(count);
	return true;
}

bool literal(std::string_view & s, std::string_view expected)
{
	if (not s.starts_with(expected))
		return false;
	s.remove_prefix(expected.size());
	return true;
}
} // namespace

namespace wivrn
{

std::string json_escape(std::string_view in)
{
	std::string out;
	out.reserve(in.size() + 2);
	for (unsigned char c: in)
	{
		switch (c)
		{
			case '"':
				out += "\\\"";
				break;
			case '\\':
				out += "\\\\";
				break;
			case '\n':
				out += "\\n";
				break;
			case '\r':
				out += "\\r";
				break;
			case '\t':
				out += "\\t";
				break;
			default:
				if (c < 0x20)
					out += std::format("\\u{:04x}", unsigned(c));
				else
					out += char(c);
		}
	}
	return out;
}

std::string take_id_from(const std::tm & local, int milliseconds)
{
	milliseconds = std::clamp(milliseconds, 0, 999);
	return std::format("hypxrtake-{:04d}{:02d}{:02d}-{:02d}{:02d}{:02d}-{:03d}",
	                   local.tm_year + 1900,
	                   local.tm_mon + 1,
	                   local.tm_mday,
	                   local.tm_hour,
	                   local.tm_min,
	                   std::min(local.tm_sec, 59),
	                   milliseconds);
}

std::string take_bundle_dirname(std::string_view take_id)
{
	if (not is_valid_take_id(take_id))
		return {};
	return std::string(take_id) + ".hypxrtake";
}

bool is_valid_take_id(std::string_view id)
{
	if (not literal(id, "hypxrtake-"))
		return false;
	if (not digits(id, 8))
		return false;
	if (not literal(id, "-"))
		return false;
	if (not digits(id, 6))
		return false;
	if (not literal(id, "-"))
		return false;
	if (not digits(id, 3))
		return false;
	return id.empty();
}

const char * to_string(take_alpha a)
{
	return a == take_alpha::premultiplied ? "premultiplied" : "straight";
}

const char * to_string(take_eye_visibility v)
{
	switch (v)
	{
		case take_eye_visibility::both:
			return "both";
		case take_eye_visibility::left:
			return "left";
		case take_eye_visibility::right:
			return "right";
		case take_eye_visibility::none:
			return "none";
	}
	return "both";
}

std::string to_json(const take_quad & q)
{
	return std::format(
	        R"({{"index":{},"name":{},"pose":{},"size":[{},{}],"visibility":"{}","view_space":{},)"
	        R"("swapchain":{},"image":{},"array_layer":{},"rect":[{},{},{},{}]}})",
	        q.index,
	        q.name ? std::format("\"{}\"", json_escape(*q.name)) : "null",
	        pose_json(q.pose),
	        f(q.size[0]),
	        f(q.size[1]),
	        to_string(q.visibility),
	        q.view_space ? "true" : "false",
	        q.swapchain,
	        q.image,
	        q.array_layer,
	        q.rect[0],
	        q.rect[1],
	        q.rect[2],
	        q.rect[3]);
}

std::string to_json(const take_telemetry_record & r)
{
	std::string eyes;
	for (size_t i = 0; i < r.eyes.size(); ++i)
	{
		const auto & e = r.eyes[i];
		if (i)
			eyes += ',';
		eyes += std::format(R"({{"pose":{},"fov":{{"l":{},"r":{},"u":{},"d":{}}}}})",
		                    pose_json(e.pose),
		                    f(e.fov.l),
		                    f(e.fov.r),
		                    f(e.fov.u),
		                    f(e.fov.d));
	}

	std::string quads;
	for (size_t i = 0; i < r.quads.size(); ++i)
	{
		if (i)
			quads += ',';
		quads += to_json(r.quads[i]);
	}

	std::string out = std::format(R"({{"t_host_ns":{},"frame":{},"head":{},"eyes":[{}],"stage_correction":{},"blend_mode":"{}","quads":[{}])",
	                              r.t_host_ns,
	                              r.frame,
	                              pose_json(r.head),
	                              eyes,
	                              r.stage_correction ? pose_json(*r.stage_correction) : "null",
	                              r.alpha_blend ? "alpha" : "opaque",
	                              quads);
	// Only the exceptional case carries the key, so the common line stays the
	// shape the compositor reads fastest.
	if (r.dropped)
		out += R"(,"dropped":true)";
	out += '}';
	return out;
}

std::string to_json(const take_clock_record & r)
{
	if (r.rtt_us)
		return std::format(R"({{"t_host_ns":{},"offset_ns":{},"rtt_us":{}}})", r.t_host_ns, r.offset_ns, *r.rtt_us);
	return std::format(R"({{"t_host_ns":{},"offset_ns":{},"rtt_us":null}})", r.t_host_ns, r.offset_ns);
}

std::string to_json(const take_audio_sidecar & s)
{
	return std::format(
	        R"({{"start_t_host_ns":{},"sample_rate_hz":{},"channels":{},"frames_written":{},"frames_dropped":{}}})",
	        s.start_t_host_ns,
	        s.sample_rate_hz,
	        s.channels,
	        s.frames_written,
	        s.frames_dropped);
}

std::optional<std::string> take_manifest_refusal(const take_manifest & m)
{
	if (not is_valid_take_id(m.take_id))
		return "take_id is not a take id";
	if (m.git_desc.empty())
		return "host.git_desc is empty";
	if (m.protocol_version_hex.empty())
		return "host.protocol_version_hex is empty";
	if (m.tree_commit.empty())
		return "host.tree_commit is empty";

	// The overlay block describes files that exist. Claiming the source ran
	// without knowing what it wrote would make a manifest that says less than
	// the bundle does.
	if (m.source_overlay)
	{
		if (m.overlay_width == 0 or m.overlay_height == 0)
			return "overlay source ran but its size was never observed";
		if (m.overlay_encoder.empty())
			return "overlay source ran but no encoder was recorded";
		if (m.overlay_target_hz == 0)
			return "overlay source ran but no target rate was recorded";
	}
	return std::nullopt;
}

std::string to_json(const take_manifest & m)
{
	std::string notes;
	for (size_t i = 0; i < m.notes.size(); ++i)
	{
		if (i)
			notes += ',';
		notes += std::format("\"{}\"", json_escape(m.notes[i]));
	}

	return std::format(
	        "{{\n"
	        "  \"take_id\": \"{}\",\n"
	        "  \"host\": {{\"git_desc\": \"{}\", \"protocol_version_hex\": \"{}\", \"tree_commit\": \"{}\"}},\n"
	        "  \"sources\": {{\"overlay\": {}, \"app_audio\": {}, \"cameras\": false, \"mic\": false}},\n"
	        "  \"overlay\": {{\"width\": {}, \"height\": {}, \"format\": \"rgba\", \"alpha\": \"{}\", \"encoder\": \"{}\", \"target_hz\": {}, \"eye_count\": 2}},\n"
	        "  \"notes\": [{}]\n"
	        "}}\n",
	        json_escape(m.take_id),
	        json_escape(m.git_desc),
	        json_escape(m.protocol_version_hex),
	        json_escape(m.tree_commit),
	        m.source_overlay ? "true" : "false",
	        m.source_app_audio ? "true" : "false",
	        m.overlay_width,
	        m.overlay_height,
	        to_string(m.overlay_alpha),
	        json_escape(m.overlay_encoder),
	        m.overlay_target_hz,
	        notes);
}

bool is_known_overlay_encoder(std::string_view name)
{
	return name == "ffv1" or name == "png" or name == "utvideo";
}

std::vector<std::string> take_overlay_ffmpeg_args(std::string_view encoder,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  uint32_t hz,
                                                  uint32_t threads,
                                                  const std::string & output)
{
	std::vector<std::string> args{
	        "-hide_banner",
	        "-loglevel", "warning",
	        "-y",
	        "-f", "rawvideo",
	        "-pix_fmt", "rgba",
	        "-s", std::format("{}x{}", width, height),
	        "-framerate", std::to_string(hz),
	        "-i", "pipe:0",
	        // Nothing may duplicate or drop a frame behind our back: the n-th
	        // frame in the file has to stay the n-th frame that was written,
	        // because that is what ties it to telemetry.jsonl.
	        "-fps_mode", "passthrough"};

	const auto append = [&args](std::initializer_list<const char *> more) {
		for (auto a: more)
			args.emplace_back(a);
	};

	// Every one of these keeps the alpha channel. That is the whole point of
	// the tap: in an alpha-blended session the composited buffer's alpha is
	// the overlay matte, and a codec that drops it -- libx264rgb, for one --
	// throws away the only thing the offline compositor cannot recompute.
	if (encoder == "png")
		append({"-c:v", "png", "-compression_level", "1", "-pix_fmt", "rgba"});
	else if (encoder == "utvideo")
		append({"-c:v", "utvideo", "-pix_fmt", "gbrap"});
	else
		// ffv1: intra only (-g 1) so a truncated file is still readable up
		// to its last complete frame, and sliced so that it threads.
		append({"-c:v", "ffv1", "-level", "3", "-coder", "1", "-context", "1",
		        "-g", "1", "-slices", "24", "-slicecrc", "0", "-pix_fmt", "bgra"});

	args.emplace_back("-threads");
	args.push_back(std::to_string(threads));
	args.push_back(output);
	return args;
}

std::vector<std::string> take_audio_ffmpeg_args(uint32_t sample_rate_hz,
                                                uint32_t channels,
                                                const std::string & output)
{
	return {
	        "-hide_banner",
	        "-loglevel", "warning",
	        "-y",
	        "-f", "s16le",
	        "-ar", std::to_string(sample_rate_hz),
	        "-ac", std::to_string(channels),
	        "-i", "pipe:0",
	        "-c:a", "flac",
	        output};
}

audio_drop_ring::audio_drop_ring(size_t capacity_frames, size_t frame_size_bytes) :
        buffer(capacity_frames * frame_size_bytes),
        frame_bytes(frame_size_bytes)
{}

size_t audio_drop_ring::push(const uint8_t * data, size_t bytes)
{
	if (frame_bytes == 0)
		return 0;
	bytes -= bytes % frame_bytes;
	if (bytes == 0)
		return 0;

	if (bytes > buffer.size() - count)
	{
		dropped_frames_count += bytes / frame_bytes;
		return 0;
	}

	size_t tail = (head + count) % buffer.size();
	size_t first = std::min(bytes, buffer.size() - tail);
	std::memcpy(buffer.data() + tail, data, first);
	if (first < bytes)
		std::memcpy(buffer.data(), data + first, bytes - first);
	count += bytes;
	return bytes / frame_bytes;
}

size_t audio_drop_ring::pop(uint8_t * out, size_t max_bytes)
{
	if (frame_bytes == 0)
		return 0;
	size_t bytes = std::min(max_bytes, count);
	bytes -= bytes % frame_bytes;
	if (bytes == 0)
		return 0;

	size_t first = std::min(bytes, buffer.size() - head);
	std::memcpy(out, buffer.data() + head, first);
	if (first < bytes)
		std::memcpy(out + first, buffer.data(), bytes - first);
	head = (head + bytes) % buffer.size();
	count -= bytes;
	return bytes;
}

} // namespace wivrn
