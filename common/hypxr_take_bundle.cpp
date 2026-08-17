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

#include "hypxr_recording_name.h"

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

// ------------------------------------------------------------ json read -----
//
// Just enough JSON to find a member of an object and to say where its value
// starts and stops. It exists because two files this format writes have to be
// read back by the host -- the association marker and the manifest a join
// rewrites -- and reaching for a parser dependency would put a library between
// the compositor's contract and the code that has to keep it. It is a scanner,
// not a validator: it answers about documents this build wrote, and answers
// "no" about everything else, which is the only two outcomes the callers act
// on.

constexpr size_t npos = std::string_view::npos;

size_t skip_ws(std::string_view t, size_t i)
{
	while (i < t.size() and (t[i] == ' ' or t[i] == '\t' or t[i] == '\n' or t[i] == '\r'))
		++i;
	return i;
}

// t[i] is the opening quote; returns the index just past the closing one.
size_t skip_string(std::string_view t, size_t i)
{
	if (i >= t.size() or t[i] != '"')
		return npos;
	for (++i; i < t.size(); ++i)
	{
		if (t[i] == '\\')
		{
			++i;
			continue;
		}
		if (t[i] == '"')
			return i + 1;
	}
	return npos;
}

// The index just past the value that starts at i.
size_t skip_value(std::string_view t, size_t i)
{
	i = skip_ws(t, i);
	if (i >= t.size())
		return npos;

	if (t[i] == '"')
		return skip_string(t, i);

	if (t[i] == '{' or t[i] == '[')
	{
		const char close = t[i] == '{' ? '}' : ']';
		int depth = 0;
		for (; i < t.size(); ++i)
		{
			if (t[i] == '"')
			{
				i = skip_string(t, i);
				if (i == npos)
					return npos;
				--i; // the loop's ++i
				continue;
			}
			if (t[i] == '{' or t[i] == '[')
				++depth;
			else if (t[i] == '}' or t[i] == ']')
			{
				--depth;
				if (depth == 0)
					return t[i] == close ? i + 1 : npos;
				if (depth < 0)
					return npos;
			}
		}
		return npos;
	}

	// A number, true, false or null: everything up to what can follow a value
	const auto end = t.find_first_of(",}] \t\n\r", i);
	return end == npos ? t.size() : end;
}

struct span
{
	size_t begin = npos;
	size_t end = npos;

	bool ok() const
	{
		return begin != npos and end != npos and begin <= end;
	}
};

// The span of the value of "key" in the object that starts at object_begin.
span member_value(std::string_view t, size_t object_begin, std::string_view key)
{
	size_t i = skip_ws(t, object_begin);
	if (i >= t.size() or t[i] != '{')
		return {};
	i = skip_ws(t, i + 1);
	if (i < t.size() and t[i] == '}')
		return {};

	while (i < t.size())
	{
		const size_t name_begin = i;
		const size_t name_end = skip_string(t, i);
		if (name_end == npos)
			return {};
		// The stored form is the escaped one; every key this format uses is
		// plain, so comparing the raw text is exact rather than approximate.
		const auto name = t.substr(name_begin + 1, name_end - name_begin - 2);

		i = skip_ws(t, name_end);
		if (i >= t.size() or t[i] != ':')
			return {};
		const size_t value_begin = skip_ws(t, i + 1);
		const size_t value_end = skip_value(t, value_begin);
		if (value_end == npos)
			return {};

		if (name == key)
			return {value_begin, value_end};

		i = skip_ws(t, value_end);
		if (i < t.size() and t[i] == ',')
		{
			i = skip_ws(t, i + 1);
			continue;
		}
		return {};
	}
	return {};
}

std::string json_unescape(std::string_view in)
{
	std::string out;
	out.reserve(in.size());
	for (size_t i = 0; i < in.size(); ++i)
	{
		if (in[i] != '\\' or i + 1 >= in.size())
		{
			out += in[i];
			continue;
		}
		switch (in[++i])
		{
			case 'n':
				out += '\n';
				break;
			case 'r':
				out += '\r';
				break;
			case 't':
				out += '\t';
				break;
			case 'b':
				out += '\b';
				break;
			case 'f':
				out += '\f';
				break;
			case 'u': {
				if (i + 4 >= in.size())
					return out;
				unsigned value = 0;
				for (int digit = 0; digit < 4; ++digit)
				{
					const char c = in[i + 1 + digit];
					value <<= 4;
					if (c >= '0' and c <= '9')
						value |= unsigned(c - '0');
					else if (c >= 'a' and c <= 'f')
						value |= unsigned(c - 'a' + 10);
					else if (c >= 'A' and c <= 'F')
						value |= unsigned(c - 'A' + 10);
					else
						return out;
				}
				i += 4;
				// Only the escapes json_escape() produces, which are all
				// below 0x20, are ever read back as characters.
				if (value < 0x80)
					out += char(value);
				break;
			}
			default:
				out += in[i];
		}
		continue;
	}
	return out;
}

// The value of a string member, unescaped.
std::optional<std::string> member_string(std::string_view t, size_t object_begin, std::string_view key)
{
	const auto value = member_value(t, object_begin, key);
	if (not value.ok() or value.end - value.begin < 2 or t[value.begin] != '"')
		return std::nullopt;
	return json_unescape(t.substr(value.begin + 1, value.end - value.begin - 2));
}

std::optional<bool> member_bool(std::string_view t, size_t object_begin, std::string_view key)
{
	const auto value = member_value(t, object_begin, key);
	if (not value.ok())
		return std::nullopt;
	const auto text = t.substr(value.begin, value.end - value.begin);
	if (text == "true")
		return true;
	if (text == "false")
		return false;
	return std::nullopt;
}

std::optional<uint32_t> member_u32(std::string_view t, size_t object_begin, std::string_view key)
{
	const auto value = member_value(t, object_begin, key);
	if (not value.ok())
		return std::nullopt;
	const auto text = t.substr(value.begin, value.end - value.begin);
	if (text.empty() or text.find_first_not_of("0123456789") != std::string_view::npos)
		return std::nullopt;
	uint64_t number = 0;
	for (char c: text)
	{
		number = number * 10 + uint64_t(c - '0');
		if (number > 0xffffffff)
			return std::nullopt;
	}
	return uint32_t(number);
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

// ------------------------------------------------------------- the join -----

std::string to_json(const take_device_association & a)
{
	return std::format(
	        "{{\n"
	        "  \"device_take_id\": \"{}\",\n"
	        "  \"requested\": {{\"cameras\": {}, \"mic\": {}, \"camera_width\": {}, \"camera_height\": {}}},\n"
	        "  \"state\": \"{}\",\n"
	        "  \"detail\": \"{}\",\n"
	        "  \"joined\": {}\n"
	        "}}\n",
	        json_escape(a.device_take_id),
	        a.cameras ? "true" : "false",
	        a.mic ? "true" : "false",
	        a.camera_width,
	        a.camera_height,
	        json_escape(a.state),
	        json_escape(a.detail),
	        a.joined ? "true" : "false");
}

std::optional<take_device_association> parse_take_device_association(std::string_view text)
{
	const size_t root = skip_ws(text, 0);
	if (root >= text.size() or text[root] != '{')
		return std::nullopt;

	take_device_association a;

	// The id is the whole point of the file: a marker without one says
	// nothing that could be acted on later.
	auto id = member_string(text, root, "device_take_id");
	if (not id)
		return std::nullopt;
	a.device_take_id = std::move(*id);

	const auto requested = member_value(text, root, "requested");
	if (not requested.ok())
		return std::nullopt;
	a.cameras = member_bool(text, requested.begin, "cameras").value_or(false);
	a.mic = member_bool(text, requested.begin, "mic").value_or(false);
	a.camera_width = member_u32(text, requested.begin, "camera_width").value_or(0);
	a.camera_height = member_u32(text, requested.begin, "camera_height").value_or(0);

	a.state = member_string(text, root, "state").value_or("");
	a.detail = member_string(text, root, "detail").value_or("");
	a.joined = member_bool(text, root, "joined").value_or(false);
	return a;
}

std::optional<take_device_files> take_device_file_names(std::string_view id)
{
	take_device_files files{
	        .cameras_record = std::string(id) + "-cameras.jsonl",
	        .camera_left = std::string(camera_subdirectory) + std::string(id) + "-camL.mp4",
	        .camera_right = std::string(camera_subdirectory) + std::string(id) + "-camR.mp4",
	        .mic_audio = std::string(id) + "-mic.wav",
	        .mic_sidecar = std::string(id) + "-mic.json",
	};

	// The whitelist the headset enforces is the definition of a name this
	// host may ask for, so it is also the definition of an id worth deriving
	// names from. Checking every one of them means no derivation can produce
	// a name the transfer would refuse later, in the middle of a join.
	for (const auto * name: {&files.cameras_record, &files.camera_left, &files.camera_right, &files.mic_audio, &files.mic_sidecar})
	{
		if (not is_valid_recording_name(*name))
			return std::nullopt;
	}
	return files;
}

void take_join_sources(take_join_result & result)
{
	result.cameras = false;
	result.mic = false;

	const auto files = take_device_file_names(result.device_take_id);
	if (not files)
		return;

	const auto landed = [&](const std::string & name) {
		return std::ranges::find(result.joined, name) != result.joined.end();
	};

	// A camera video without the record has no timeline to place it on, and
	// the compositor would have to guess at one. One eye is a source; no
	// record is not.
	result.cameras = landed(files->cameras_record) and (landed(files->camera_left) or landed(files->camera_right));
	// The sidecar is metadata about the track, not the track.
	result.mic = landed(files->mic_audio);
}

std::vector<std::string> take_join_notes(const take_join_result & result)
{
	std::vector<std::string> notes;

	if (result.device_take_id.empty())
		notes.push_back("no device-side take was joined into this bundle");
	else if (result.joined.empty())
		notes.push_back("device take " + result.device_take_id +
		                " belongs to this bundle but none of its files were joined into it");
	else
	{
		std::string list;
		for (const auto & name: result.joined)
		{
			if (not list.empty())
				list += ", ";
			list += name;
		}
		notes.push_back("joined device take " + result.device_take_id + ": " + list);
	}

	for (const auto & note: result.notes)
		notes.push_back(note);
	return notes;
}

std::optional<std::string> take_manifest_joined(std::string_view manifest_json, const take_join_result & result)
{
	const size_t root = skip_ws(manifest_json, 0);
	if (root >= manifest_json.size() or manifest_json[root] != '{')
		return std::nullopt;

	const auto sources = member_value(manifest_json, root, "sources");
	if (not sources.ok())
		return std::nullopt;
	const auto cameras = member_value(manifest_json, sources.begin, "cameras");
	const auto mic = member_value(manifest_json, sources.begin, "mic");
	const auto notes = member_value(manifest_json, root, "notes");
	if (not cameras.ok() or not mic.ok() or not notes.ok())
		return std::nullopt;

	// Both flags have to be booleans already: a manifest whose sources say
	// something else is not one this build wrote.
	for (const auto & flag: {cameras, mic})
	{
		const auto text = manifest_json.substr(flag.begin, flag.end - flag.begin);
		if (text != "true" and text != "false")
			return std::nullopt;
	}
	if (manifest_json[notes.begin] != '[' or notes.end < notes.begin + 2 or manifest_json[notes.end - 1] != ']')
		return std::nullopt;

	// A join only ever adds. Turning a source back off would mean the
	// manifest had claimed files that are not there, which is the one thing
	// the ordering rule exists to prevent.
	const bool camera_flag = result.cameras or manifest_json.substr(cameras.begin, cameras.end - cameras.begin) == "true";
	const bool mic_flag = result.mic or manifest_json.substr(mic.begin, mic.end - mic.begin) == "true";

	// A join may be run again -- that is how an interrupted one is finished --
	// so a note the manifest already carries is not added a second time.
	const auto existing_notes = manifest_json.substr(notes.begin, notes.end - notes.begin);
	std::string added;
	for (const auto & note: take_join_notes(result))
	{
		const auto entry = std::format("\"{}\"", json_escape(note));
		if (existing_notes.find(entry) != std::string_view::npos)
			continue;
		if (not added.empty())
			added += ',';
		added += entry;
	}
	// An empty array has nothing to separate the first entry from.
	const bool empty_notes = skip_ws(manifest_json, notes.begin + 1) == notes.end - 1;
	if (not empty_notes and not added.empty())
		added.insert(added.begin(), ',');

	// Applied last first, so an earlier edit cannot move a later one's span.
	struct edit
	{
		size_t begin;
		size_t end;
		std::string text;
	};
	std::vector<edit> edits{
	        {cameras.begin, cameras.end, camera_flag ? "true" : "false"},
	        {mic.begin, mic.end, mic_flag ? "true" : "false"},
	        {notes.end - 1, notes.end - 1, added},
	};
	std::ranges::sort(edits, [](const edit & a, const edit & b) { return a.begin > b.begin; });

	std::string out(manifest_json);
	for (const auto & e: edits)
		out.replace(e.begin, e.end - e.begin, e.text);
	return out;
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
