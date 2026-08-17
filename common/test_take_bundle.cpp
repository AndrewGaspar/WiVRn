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

// The .hypxrtake contract, checked without a headset: names, the exact JSON the
// offline compositor parses, the drop accounting, and the rule that decides
// whether a manifest may be written at all.

#include "hypxr_take_bundle.h"

#include <cassert>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

using namespace wivrn;

namespace
{
std::tm at(int y, int mo, int d, int h, int mi, int s)
{
	std::tm t{};
	t.tm_year = y - 1900;
	t.tm_mon = mo - 1;
	t.tm_mday = d;
	t.tm_hour = h;
	t.tm_min = mi;
	t.tm_sec = s;
	return t;
}

take_manifest complete_manifest()
{
	take_manifest m;
	m.take_id = "hypxrtake-20260817-101112-007";
	m.git_desc = "v26.6.2";
	m.protocol_version_hex = "0x593b34ecc1a02b60";
	m.tree_commit = "38a8cdfe";
	m.source_overlay = true;
	m.source_app_audio = true;
	m.overlay_width = 2064;
	m.overlay_height = 2208;
	m.overlay_encoder = "ffv1";
	m.overlay_target_hz = 45;
	m.overlay_alpha = take_alpha::premultiplied;
	return m;
}

bool contains(const std::string & haystack, const std::string & needle)
{
	return haystack.find(needle) != std::string::npos;
}
} // namespace

int main()
{
	// ------------------------------------------------------------ naming --
	assert(take_id_from(at(2026, 8, 17, 10, 11, 12), 7) == "hypxrtake-20260817-101112-007");
	assert(take_id_from(at(2026, 12, 1, 0, 0, 0), 999) == "hypxrtake-20261201-000000-999");
	// A leap second is not a fourth digit
	assert(take_id_from(at(2026, 12, 31, 23, 59, 60), 0) == "hypxrtake-20261231-235959-000");
	// Milliseconds are always three digits, never negative
	assert(take_id_from(at(2026, 1, 2, 3, 4, 5), -1) == "hypxrtake-20260102-030405-000");
	assert(take_id_from(at(2026, 1, 2, 3, 4, 5), 12345) == "hypxrtake-20260102-030405-999");

	assert(is_valid_take_id("hypxrtake-20260817-101112-007"));
	assert(not is_valid_take_id("hypxrtake-20260817-101112-7"));
	assert(not is_valid_take_id("hypxrtake-20260817-101112-007.hypxrtake"));
	assert(not is_valid_take_id("hypxr-20260817-101112-007"));
	assert(not is_valid_take_id("../hypxrtake-20260817-101112-007"));
	assert(not is_valid_take_id(""));

	assert(take_bundle_dirname("hypxrtake-20260817-101112-007") == "hypxrtake-20260817-101112-007.hypxrtake");
	// A name that is not a take id can never become a directory name
	assert(take_bundle_dirname("../etc").empty());
	assert(take_bundle_dirname("hypxrtake-20260817-101112-007/..").empty());

	// -------------------------------------------------------- telemetry ---
	{
		take_telemetry_record r;
		r.t_host_ns = 123456789012345;
		r.frame = 42;
		r.head.pos = {0.0f, 1.62f, -0.25f};
		r.head.quat = {0, 0.3826834f, 0, 0.9238795f};
		r.eyes[0].pose.pos = {-0.032f, 1.6f, 0.0f};
		r.eyes[0].pose.quat = {0, 0, 0, 1};
		r.eyes[0].fov = {-0.9f, 0.9f, 0.85f, -0.95f};
		r.eyes[1].pose.pos = {0.032f, 1.6f, 0.0f};
		r.eyes[1].pose.quat = {0, 0, 0, 1};
		r.eyes[1].fov = {-0.9f, 0.9f, 0.85f, -0.95f};
		r.alpha_blend = true;

		const auto j = to_json(r);
		// Field names are the contract; spell them out rather than
		// round-tripping through a parser this tree does not have.
		assert(contains(j, "\"t_host_ns\":123456789012345"));
		assert(contains(j, "\"frame\":42"));
		// The head is recorded, not left to be approximated from the eyes
		assert(contains(j, "\"head\":{\"pos\":[0,1.62,-0.25],\"quat\":[0,0.382683396,0,0.923879504]}"));
		assert(contains(j, "\"eyes\":["));
		assert(contains(j, "\"pos\":[-0.0320000015,1.60000002,0]"));
		assert(contains(j, "\"quat\":[0,0,0,1]"));
		assert(contains(j, "\"fov\":{\"l\":-0.899999976,\"r\":0.899999976,\"u\":0.850000024,\"d\":-0.949999988}"));
		assert(contains(j, "\"stage_correction\":null"));
		assert(contains(j, "\"blend_mode\":\"alpha\""));
		// A frame with no quad layers still carries the key, so a reader
		// never has to tell "no quads" from "an older take"
		assert(contains(j, "\"quads\":[]"));
		// A frame that was not dropped does not say so
		assert(not contains(j, "dropped"));
		assert(j.front() == '{' and j.back() == '}');
		// One line, always
		assert(j.find('\n') == std::string::npos);

		r.alpha_blend = false;
		r.dropped = true;
		r.stage_correction = take_pose{{0.1f, 0, -0.2f}, {0, 0.7071f, 0, 0.7071f}};
		const auto j2 = to_json(r);
		assert(contains(j2, "\"blend_mode\":\"opaque\""));
		assert(contains(j2, "\"dropped\":true"));
		assert(contains(j2, "\"stage_correction\":{\"pos\":[0.100000001,0,-0.200000003]"));

		// A pose that is not finite still has to produce parseable JSON
		r.eyes[0].pose.pos[0] = std::numeric_limits<float>::quiet_NaN();
		r.eyes[0].fov.l = std::numeric_limits<float>::infinity();
		const auto j3 = to_json(r);
		assert(not contains(j3, "nan"));
		assert(not contains(j3, "inf"));
	}

	// -------------------------------------------------------- quads (B) ---
	{
		take_quad q;
		q.index = 2;
		q.pose.pos = {0.4f, 0.1f, -1.5f};
		q.pose.quat = {0, 0, 0, 1};
		q.size = {1.2f, 0.675f};
		q.visibility = take_eye_visibility::both;
		q.swapchain = 5;
		q.image = 1;
		q.array_layer = 0;
		q.rect = {0, 0, 1920, 1080};

		assert(to_json(q) ==
		       R"({"index":2,"name":null,"pose":{"pos":[0.400000006,0.100000001,-1.5],"quat":[0,0,0,1]},)"
		       R"("size":[1.20000005,0.675000012],"visibility":"both","view_space":false,)"
		       R"("swapchain":5,"image":1,"array_layer":0,"rect":[0,0,1920,1080]})");

		// A head-locked layer is a different thing from one that merely
		// arrived head-relative, and the re-renderer has to be told which
		q.view_space = true;
		assert(contains(to_json(q), "\"view_space\":true"));
		q.view_space = false;

		// Every visibility spells out, because "0" would not
		q.visibility = take_eye_visibility::left;
		assert(contains(to_json(q), "\"visibility\":\"left\""));
		q.visibility = take_eye_visibility::right;
		assert(contains(to_json(q), "\"visibility\":\"right\""));
		q.visibility = take_eye_visibility::none;
		assert(contains(to_json(q), "\"visibility\":\"none\""));

		// The name field exists now so readers can be written against it,
		// and escapes when something eventually fills it in
		q.name = "DP-3 \"main\"";
		assert(contains(to_json(q), R"("name":"DP-3 \"main\"")"));

		// Quads ride the frame record they belong to, in submission order
		take_telemetry_record r;
		take_quad a, b;
		a.index = 0;
		a.swapchain = 1;
		b.index = 1;
		b.swapchain = 2;
		r.quads = {a, b};
		const auto j = to_json(r);
		assert(contains(j, R"("quads":[{"index":0,)"));
		assert(j.find("\"swapchain\":1") < j.find("\"swapchain\":2"));
		assert(j.find('\n') == std::string::npos);
	}

	// ------------------------------------------------------------ clock ---
	{
		take_clock_record c{.t_host_ns = 5, .offset_ns = -1234567, .rtt_us = 4200};
		assert(to_json(c) == R"({"t_host_ns":5,"offset_ns":-1234567,"rtt_us":4200})");
		c.rtt_us.reset();
		assert(to_json(c) == R"({"t_host_ns":5,"offset_ns":-1234567,"rtt_us":null})");
	}

	// ------------------------------------------------------------ audio ---
	{
		take_audio_sidecar s{
		        .start_t_host_ns = 99,
		        .sample_rate_hz = 48000,
		        .channels = 2,
		        .frames_written = 480000,
		        .frames_dropped = 12,
		};
		assert(to_json(s) == R"({"start_t_host_ns":99,"sample_rate_hz":48000,"channels":2,"frames_written":480000,"frames_dropped":12})");
	}

	// --------------------------------------------------------- manifest ---
	{
		const auto m = complete_manifest();
		assert(not take_manifest_refusal(m));

		const auto j = to_json(m);
		assert(contains(j, "\"take_id\": \"hypxrtake-20260817-101112-007\""));
		assert(contains(j, "\"protocol_version_hex\": \"0x593b34ecc1a02b60\""));
		assert(contains(j, "\"sources\": {\"overlay\": true, \"app_audio\": true, \"cameras\": false, \"mic\": false}"));
		assert(contains(j, "\"format\": \"rgba\""));
		// The compositor cannot infer this from the pixels and gets it
		// visibly wrong either way, so it is always stated
		assert(contains(j, "\"alpha\": \"premultiplied\""));
		assert(contains(j, "\"eye_count\": 2"));
		{
			auto straight = complete_manifest();
			straight.overlay_alpha = take_alpha::straight;
			assert(contains(to_json(straight), "\"alpha\": \"straight\""));
		}
		assert(to_string(take_alpha::straight) == std::string("straight"));
		assert(to_string(take_alpha::premultiplied) == std::string("premultiplied"));
		assert(contains(j, "\"notes\": []"));

		// Every required piece of provenance is required
		for (auto field: {&take_manifest::git_desc, &take_manifest::protocol_version_hex, &take_manifest::tree_commit})
		{
			auto broken = complete_manifest();
			broken.*field = "";
			assert(take_manifest_refusal(broken));
		}
		{
			auto broken = complete_manifest();
			broken.take_id = "not-a-take";
			assert(take_manifest_refusal(broken));
		}

		// An overlay that ran has to say what it wrote
		{
			auto broken = complete_manifest();
			broken.overlay_width = 0;
			assert(take_manifest_refusal(broken));
			broken = complete_manifest();
			broken.overlay_encoder.clear();
			assert(take_manifest_refusal(broken));
			broken = complete_manifest();
			broken.overlay_target_hz = 0;
			assert(take_manifest_refusal(broken));
		}

		// An overlay that never ran does not have to
		{
			auto empty = complete_manifest();
			empty.source_overlay = false;
			empty.overlay_width = 0;
			empty.overlay_height = 0;
			empty.overlay_encoder.clear();
			empty.overlay_target_hz = 0;
			assert(not take_manifest_refusal(empty));
			assert(contains(to_json(empty), "\"overlay\": false"));
		}

		// Notes survive a quote
		{
			auto noted = complete_manifest();
			noted.notes = {"headset disconnected mid-take", R"(--out "odd\path")"};
			const auto nj = to_json(noted);
			assert(contains(nj, R"("headset disconnected mid-take")"));
			assert(contains(nj, R"(--out \"odd\\path\")"));
		}
	}

	// ----------------------------------------------------------- ffmpeg ---
	{
		assert(is_known_overlay_encoder("ffv1"));
		assert(is_known_overlay_encoder("png"));
		assert(is_known_overlay_encoder("utvideo"));
		// The alpha channel is the overlay matte, so a codec that cannot
		// carry it -- libx264rgb, notably -- is not an option here.
		assert(not is_known_overlay_encoder("libx264rgb"));
		assert(not is_known_overlay_encoder(""));

		const auto has = [](const std::vector<std::string> & args, std::string_view flag, std::string_view value) {
			for (size_t i = 0; i + 1 < args.size(); ++i)
			{
				if (args[i] == flag and args[i + 1] == value)
					return true;
			}
			return false;
		};

		for (auto encoder: {"ffv1", "png", "utvideo"})
		{
			const auto args = take_overlay_ffmpeg_args(encoder, 2064, 2208, 45, 8, "/tmp/eye0.mkv");
			// The input side never varies: raw RGBA frames on stdin,
			// at the take's target rate.
			assert(has(args, "-f", "rawvideo"));
			assert(has(args, "-pix_fmt", "rgba"));
			assert(has(args, "-s", "2064x2208"));
			assert(has(args, "-framerate", "45"));
			assert(has(args, "-i", "pipe:0"));
			// Nothing may duplicate or drop a frame: the n-th frame in
			// the file has to stay the n-th frame written.
			assert(has(args, "-fps_mode", "passthrough"));
			assert(has(args, "-c:v", encoder));
			assert(has(args, "-threads", "8"));
			assert(args.back() == "/tmp/eye0.mkv");
			// Whatever the codec, the output pixel format keeps alpha
			const bool alpha_out = has(args, "-pix_fmt", "rgba") or
			                       has(args, "-pix_fmt", "bgra") or
			                       has(args, "-pix_fmt", "gbrap");
			assert(alpha_out);
		}
		// The default is ffv1, and an unknown name does not silently
		// produce something else
		assert(take_overlay_ffmpeg_args("ffv1", 8, 8, 90, 1, "o") ==
		       take_overlay_ffmpeg_args("something-else", 8, 8, 90, 1, "o"));

		const auto audio = take_audio_ffmpeg_args(48000, 2, "/tmp/app.flac");
		assert(has(audio, "-f", "s16le"));
		assert(has(audio, "-ar", "48000"));
		assert(has(audio, "-ac", "2"));
		assert(has(audio, "-i", "pipe:0"));
		assert(has(audio, "-c:a", "flac"));
		assert(audio.back() == "/tmp/app.flac");
	}

	assert(json_escape("plain") == "plain");
	assert(json_escape("a\"b\\c\nd") == "a\\\"b\\\\c\\nd");
	assert(json_escape(std::string_view("\x01", 1)) == "\\u0001");

	// ------------------------------------------------------ frame queue ---
	{
		drop_oldest_ring<int> q(3);
		assert(q.capacity() == 3 and q.empty() and q.dropped() == 0);
		assert(q.push(1) and q.push(2) and q.push(3));
		assert(q.size() == 3 and q.dropped() == 0);

		// Full: the oldest goes, and it is counted
		assert(not q.push(4));
		assert(q.size() == 3 and q.dropped() == 1);
		assert(*q.pop() == 2);
		assert(*q.pop() == 3);
		assert(*q.pop() == 4);
		assert(not q.pop());
		assert(q.dropped() == 1);

		// Drops accumulate across the life of the take, they are not a
		// high-water mark
		for (int i = 0; i < 10; ++i)
			q.push(i);
		assert(q.dropped() == 1 + 7);
		assert(q.size() == 3);

		// A zero-capacity ring drops everything rather than reading past
		// the end of nothing
		drop_oldest_ring<int> none(0);
		assert(not none.push(1));
		assert(none.dropped() == 1 and not none.pop());
	}

	// ------------------------------------------------------ audio queue ---
	{
		constexpr size_t frame = 4; // s16 stereo
		audio_drop_ring ring(8, frame);
		assert(ring.frame_size() == frame and ring.frames_held() == 0);

		std::vector<uint8_t> in(6 * frame);
		for (size_t i = 0; i < in.size(); ++i)
			in[i] = uint8_t(i);

		assert(ring.push(in.data(), in.size()) == 6);
		assert(ring.frames_held() == 6);

		// A partial frame is never accepted
		assert(ring.push(in.data(), frame - 1) == 0);
		assert(ring.frames_held() == 6 and ring.dropped_frames() == 0);

		// A chunk that does not fit is dropped whole and counted whole
		assert(ring.push(in.data(), 4 * frame) == 0);
		assert(ring.frames_held() == 6 and ring.dropped_frames() == 4);

		std::vector<uint8_t> out(6 * frame, 0xee);
		assert(ring.pop(out.data(), out.size()) == 6 * frame);
		assert(std::memcmp(out.data(), in.data(), in.size()) == 0);
		assert(ring.frames_held() == 0);

		// Wrap-around keeps the bytes in order
		assert(ring.push(in.data(), 6 * frame) == 6);
		assert(ring.push(in.data(), 2 * frame) == 2);
		std::vector<uint8_t> out2(8 * frame, 0xee);
		assert(ring.pop(out2.data(), out2.size()) == 8 * frame);
		assert(std::memcmp(out2.data(), in.data(), 6 * frame) == 0);
		assert(std::memcmp(out2.data() + 6 * frame, in.data(), 2 * frame) == 0);

		// A pop smaller than a frame takes nothing
		ring.push(in.data(), frame);
		assert(ring.pop(out2.data(), frame - 1) == 0);
		assert(ring.frames_held() == 1);
	}

	return 0;
}
