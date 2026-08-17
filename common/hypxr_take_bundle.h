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

#pragma once

// The .hypxrtake bundle format: names, records and the completeness rule.
//
// Everything here is pure -- no clock, no filesystem, no Vulkan, no monado --
// because it is the contract the offline compositor is written against, and a
// contract that can only be checked by running a headset is not a contract. The
// take machinery that does have a clock and a GPU lives in
// server/driver/hypxr_take.h and calls into this.

#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wivrn
{

// ---------------------------------------------------------------- naming ----

// "hypxrtake-YYYYMMDD-HHMMSS-mmm", the take_id that names the bundle and is
// repeated inside its manifest. Local time, like every other user-facing name
// this project produces; milliseconds are what keeps two takes started in the
// same second apart.
std::string take_id_from(const std::tm & local, int milliseconds);

// "<take_id>.hypxrtake" -- the bundle directory name.
std::string take_bundle_dirname(std::string_view take_id);

// A take_id this build could itself have produced. Used to refuse to treat an
// arbitrary directory as a bundle.
bool is_valid_take_id(std::string_view take_id);

// ---------------------------------------------------------------- records ---

// Quaternion component order is x, y, z, w -- the OpenXR order, so a reader
// never has to guess which convention a file was written in.
struct take_pose
{
	std::array<float, 3> pos{};
	std::array<float, 4> quat{0, 0, 0, 1};
};

// Tangents of the half-angles as OpenXR reports them, in radians, left/right/
// up/down. Left and down are normally negative.
struct take_fov
{
	float l = 0;
	float r = 0;
	float u = 0;
	float d = 0;
};

struct take_eye
{
	take_pose pose;
	take_fov fov;
};

// Whether the colour channels of the recorded overlay have already been
// multiplied by alpha. The offline compositor cannot infer this from the pixels
// and gets it visibly wrong either way, so it is recorded rather than assumed.
//
// WiVRn's answer is premultiplied; see docs/hypxrtake-host-capture.md for the
// evidence, including the one narrow case where it is not and the take says so
// in manifest.notes. Note the order the two operations happen in: the multiply
// is done in LINEAR light and the sRGB encode is applied afterwards, so a byte
// in the file is srgb_encode(colour_linear * alpha). Undoing it means
// linearising first, dividing, then re-encoding.
enum class take_alpha : uint8_t
{
	straight, // unassociated: colour is independent of alpha
	premultiplied,
};

const char * to_string(take_alpha);

enum class take_eye_visibility : uint8_t
{
	both,
	left,
	right,
	none,
};

const char * to_string(take_eye_visibility);

// One quad composition layer, as submitted for one frame. This is the Grade B
// record: content plus placement, enough for the offline compositor to
// re-render the layer itself at any resolution instead of reprojecting the
// matte it was baked into.
//
// The pose is HEAD-RELATIVE, not world: OpenXR's state tracker re-expresses
// every layer pose relative to the head device before the compositor ever sees
// it, whatever reference space the application submitted it in. Compose it with
// the record's head pose to put it in the same space as the eye poses -- unless
// view_space is set, in which case head-relative is where it is meant to stay.
struct take_quad
{
	// Composition order within the frame, back to front, as the application
	// submitted them. The re-renderer needs it and nothing else carries it.
	uint32_t index = 0;
	// Nothing in an OpenXR composition layer names it. Recorded as null
	// until some channel does, so readers can be written against the field
	// now rather than against its absence.
	std::optional<std::string> name;
	take_pose pose;
	// Width and height in metres.
	std::array<float, 2> size{};
	take_eye_visibility visibility = take_eye_visibility::both;
	// The layer is locked to the head rather than to the room: the pose is
	// meant to stay head-relative and only be adjusted for the IPD. Without
	// this the pose is head-relative only as an artefact of how it was
	// submitted, and gets re-anchored to the head's live pose at composite
	// time. Recording which of the two it is decides whether a re-render
	// leaves the layer stuck to the viewer or nails it to the room.
	bool view_space = false;

	// Which pixels this frame drew from. swapchain is a small id assigned in
	// order of first appearance within the take: OpenXR swapchains have no
	// identity of their own that survives leaving the compositor.
	uint32_t swapchain = 0;
	uint32_t image = 0;
	uint32_t array_layer = 0;
	// x, y, width, height in texels.
	std::array<int32_t, 4> rect{};
};

// One line of telemetry.jsonl: one composited frame, whether or not its pixels
// survived to the video.
struct take_telemetry_record
{
	// Host CLOCK_MONOTONIC, the same clock family the stream timestamps are
	// derived from before they are mapped into headset time.
	int64_t t_host_ns = 0;
	// Composited-frame index within the take, from 0, gap-free. The n-th
	// frame in overlay/eyeN.mkv is the n-th record with dropped == false.
	uint64_t frame = 0;
	// The head pose the eyes and the quads hang off, in the same tracking
	// space as the stamped eye poses. Recorded rather than left to be
	// approximated as the midpoint of the two eyes: that approximation is
	// wrong by the eye-relation offset, and every quad pose in this record is
	// expressed relative to this pose, so getting it from the source matters
	// twice.
	take_pose head;
	std::array<take_eye, 2> eyes{};
	// The STAGE correction actually accumulated at this frame, or nothing
	// when the runtime has never moved STAGE under this session. Recorded
	// even though the correction is ingress-only: the compositor needs the
	// tracking-origin story, not just the poses.
	std::optional<take_pose> stage_correction;
	// True for XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND.
	bool alpha_blend = false;
	// Every quad layer this frame composited, in submission order. Empty on
	// the fast path, where the frame is one projection layer and there is
	// nothing to re-render.
	std::vector<take_quad> quads;
	// The frame was composited and stamped, but its pixels never reached the
	// encoder -- readback queue full, or the encoder behind.
	bool dropped = false;
};

std::string to_json(const take_quad &);
std::string to_json(const take_telemetry_record &);

// One line of clock.jsonl.
struct take_clock_record
{
	int64_t t_host_ns = 0;
	// device_clock - host_clock, as WiVRn's timesync estimator has it.
	int64_t offset_ns = 0;
	// Smoothed TCP round trip of the control connection, when the kernel
	// will answer for it. Absent rather than zero when it will not.
	std::optional<uint32_t> rtt_us;
};

std::string to_json(const take_clock_record &);

// audio/app.json
struct take_audio_sidecar
{
	int64_t start_t_host_ns = 0;
	uint32_t sample_rate_hz = 0;
	uint32_t channels = 0;
	uint64_t frames_written = 0;
	uint64_t frames_dropped = 0;
};

std::string to_json(const take_audio_sidecar &);

// manifest.json. Written last, and only when complete: a manifest present means
// the bundle is whole, so a take killed mid-flight leaves a directory with no
// manifest and nothing has to be guessed about it.
struct take_manifest
{
	std::string take_id;

	std::string git_desc;
	std::string protocol_version_hex; // "0x...." as the server prints it
	std::string tree_commit;

	bool source_overlay = false;
	bool source_app_audio = false;
	// The device-side sources. Always written false by the process that
	// records the host half: it has no way of knowing whether the headset's
	// files ever reached the bundle. They are flipped afterwards, by
	// take_manifest_joined() below, and only once the files are in place.
	static constexpr bool source_cameras = false;
	static constexpr bool source_mic = false;

	uint32_t overlay_width = 0;
	uint32_t overlay_height = 0;
	std::string overlay_encoder;
	uint32_t overlay_target_hz = 0;
	take_alpha overlay_alpha = take_alpha::straight;

	std::vector<std::string> notes;
};

// Why this manifest may not be written, or nothing when it may. The rule is the
// whole point of writing the manifest last, so it is stated once, here, and
// tested.
std::optional<std::string> take_manifest_refusal(const take_manifest &);

std::string to_json(const take_manifest &);

// ------------------------------------------------------------ the join ------
//
// A full-fidelity take has two halves recorded by two machines: the host's
// overlay, audio and telemetry, and the headset's passthrough cameras and raw
// microphone. One bundle holds both, which means something has to remember
// which device-side take belongs to which bundle, and something has to decide
// what the manifest may claim once the device files have been transferred into
// it. Both are pure decisions, so both are here rather than in the CLI that
// performs the transfer.

// The file that remembers the association, written into the bundle the moment
// the device half is asked for -- before a single byte can have been
// transferred, and whether or not the headset agreed to record anything. A
// bundle that knows which take it is waiting for can be finished later; one
// that does not is a directory of files nobody can pair up again.
inline constexpr std::string_view take_device_association_filename = ".device-take.json";

struct take_device_association
{
	// The id the headset chose, or empty when the device half never
	// started. It is not the host take's id: the two are chosen on two
	// machines from two clocks, and pretending otherwise would silently
	// pair a bundle with the wrong take.
	std::string device_take_id;

	// What was asked for, which is not what was granted.
	bool cameras = false;
	bool mic = false;
	uint32_t camera_width = 0;
	uint32_t camera_height = 0;

	// The headset's own word: its recorder state ("requesting_consent",
	// "starting", ...), or "refused" when the request never became a take.
	std::string state;
	std::string detail;

	// The files are in the bundle and the manifest says so. Written last, so
	// a marker that says false is only ever pessimistic.
	bool joined = false;
};

std::string to_json(const take_device_association &);

// Nothing, when the text is not an association file this build wrote. A marker
// that cannot be read is not guessed at: the bundle is then simply one whose
// device half has to be joined by hand.
std::optional<take_device_association> parse_take_device_association(std::string_view);

// The five names a device-side take can have produced, given its id. Derived in
// one place because two separate things have to agree about them: the headset's
// transfer whitelist, which matches by name, and the offline compositor, which
// discovers by suffix.
struct take_device_files
{
	std::string cameras_record; // <id>-cameras.jsonl
	std::string camera_left;    // cameras/<id>-camL.mp4
	std::string camera_right;   // cameras/<id>-camR.mp4
	std::string mic_audio;      // <id>-mic.wav
	std::string mic_sidecar;    // <id>-mic.json
};

// Nothing when the id is not one a device take could have produced. Unlike a
// host take_id, a device take id may carry a de-duplication counter, so this is
// deliberately not is_valid_take_id().
std::optional<take_device_files> take_device_file_names(std::string_view device_take_id);

// What one join achieved. Built from what actually landed in the bundle, never
// from what was asked for.
struct take_join_result
{
	std::string device_take_id;
	bool cameras = false;
	bool mic = false;
	// Bundle-relative names, in the order they were joined.
	std::vector<std::string> joined;
	// What could not be joined, and why, already phrased for the manifest.
	std::vector<std::string> notes;
};

// Which device sources a set of joined names actually backs. The manifest's
// sources are a claim about files that are in the bundle, so this reads the
// names that landed and nothing else:
//
//   cameras -- the camera record and at least one camera video. Videos without
//              the record have no timeline and are not a source.
//   mic     -- the microphone track. Its sidecar is metadata, not the source.
void take_join_sources(take_join_result &);

// The notes a join adds to the manifest: what was joined, or why nothing was.
std::vector<std::string> take_join_notes(const take_join_result &);

// The manifest a bundle should carry once its device half has been joined into
// it, or nothing when the text is not a manifest of the shape this build
// writes. A manifest that cannot be read must not be rewritten -- leaving a
// readable host-only bundle alone is always better than replacing it with
// something no reader was written against.
//
// Only ever call this after the files are in the bundle. The manifest is the
// bundle's own statement about itself, and this is the moment it starts
// claiming the device sources.
std::optional<std::string> take_manifest_joined(std::string_view manifest_json, const take_join_result &);

// ---------------------------------------------------------------- ffmpeg ----

// The encoder command lines belong with the format, not with the GPU code that
// happens to feed them: they are what decides whether overlay/eyeN.mkv carries
// an alpha channel, and whether its n-th frame is still the n-th frame that was
// written. Kept here so that can be checked without a headset.

// Whether this build will accept the name as an overlay encoder.
bool is_known_overlay_encoder(std::string_view);

// Arguments after argv[0]. Reads raw RGBA from stdin; the destination path is
// last.
std::vector<std::string> take_overlay_ffmpeg_args(std::string_view encoder,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  uint32_t hz,
                                                  uint32_t threads,
                                                  const std::string & output);

// Reads interleaved signed 16-bit PCM from stdin, writes flac.
std::vector<std::string> take_audio_ffmpeg_args(uint32_t sample_rate_hz,
                                                uint32_t channels,
                                                const std::string & output);

// ----------------------------------------------------------------- queues ---

// A bounded ring that answers a full push by evicting the oldest element and
// counting it. The compositor must never wait on a recorder, so this is the
// only shape of back pressure a take is allowed to apply: none.
//
// Not thread safe by itself -- hypxr_take wraps it. Kept separate so the drop
// accounting can be tested without threads.
template <typename T>
class drop_oldest_ring
{
	std::vector<T> slots;
	size_t head = 0; // next to pop
	size_t count = 0;
	uint64_t dropped_count = 0;

public:
	explicit drop_oldest_ring(size_t capacity) :
	        slots(capacity)
	{}

	size_t capacity() const
	{
		return slots.size();
	}

	size_t size() const
	{
		return count;
	}

	bool empty() const
	{
		return count == 0;
	}

	uint64_t dropped() const
	{
		return dropped_count;
	}

	// Returns false when an element had to be evicted to make room.
	bool push(T value)
	{
		bool evicted = false;
		if (capacity() == 0)
		{
			++dropped_count;
			return false;
		}
		if (count == capacity())
		{
			head = (head + 1) % capacity();
			--count;
			++dropped_count;
			evicted = true;
		}
		slots[(head + count) % capacity()] = std::move(value);
		++count;
		return not evicted;
	}

	std::optional<T> pop()
	{
		if (count == 0)
			return std::nullopt;
		T value = std::move(slots[head]);
		head = (head + 1) % capacity();
		--count;
		return value;
	}
};

// A bounded byte ring for PCM. The producer is a realtime audio callback, so a
// full ring drops the arriving chunk whole rather than tearing it: a hole in
// the recording is recoverable from the frame count, half a frame is not.
class audio_drop_ring
{
	std::vector<uint8_t> buffer;
	size_t frame_bytes;
	size_t head = 0;
	size_t count = 0; // bytes held
	uint64_t dropped_frames_count = 0;

public:
	audio_drop_ring(size_t capacity_frames, size_t frame_size_bytes);

	size_t frame_size() const
	{
		return frame_bytes;
	}

	size_t frames_held() const
	{
		return frame_bytes ? count / frame_bytes : 0;
	}

	uint64_t dropped_frames() const
	{
		return dropped_frames_count;
	}

	// Whole frames only. Returns the number of frames accepted, which is
	// either all of them or none.
	size_t push(const uint8_t * data, size_t bytes);

	// Copies out up to max_bytes, truncated to whole frames. Returns bytes.
	size_t pop(uint8_t * out, size_t max_bytes);
};

// ------------------------------------------------------------------ misc ----

// Minimal JSON string escaping: the only strings a bundle carries are paths,
// encoder names and notes, but a note quoting a caller's --out has to survive.
std::string json_escape(std::string_view);

} // namespace wivrn
