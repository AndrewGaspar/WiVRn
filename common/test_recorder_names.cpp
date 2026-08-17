#include "hypxr_recording_name.h"

#include <cassert>

using namespace wivrn;

int main()
{
	// The names HypxrRecordingFiles actually produces
	assert(is_valid_recording_name("hypxr-20260814-163301-123.mp4"));
	assert(is_valid_recording_name("hypxr-20260814-163301-123.json"));
	assert(is_valid_recording_name("hypxr-20260814-163301-123-1.mp4"));
	assert(is_valid_recording_name("hypxr-20260814-163301-123-9999.json"));

	// An in-progress capture is not pullable
	assert(not is_valid_recording_name("hypxr-20260814-163301-123.mp4.partial"));
	assert(not is_valid_recording_name("hypxr-20260814-163301-123.partial"));

	// Nothing else in the recorder directory is pullable either
	assert(not is_valid_recording_name("status.json"));
	assert(not is_valid_recording_name("status.json.tmp"));
	assert(not is_valid_recording_name(""));

	// No escape from the recorder output directory
	assert(not is_valid_recording_name("."));
	assert(not is_valid_recording_name(".."));
	assert(not is_valid_recording_name("../hypxr-20260814-163301-123.mp4"));
	assert(not is_valid_recording_name("hypxr-20260814-163301-123.mp4/../../../etc/passwd"));
	assert(not is_valid_recording_name("/sdcard/hypxr-20260814-163301-123.mp4"));
	assert(not is_valid_recording_name("sub/hypxr-20260814-163301-123.mp4"));
	assert(not is_valid_recording_name(std::string_view("hypxr-20260814-163301-123.mp4\0/etc/passwd", 41)));

	// The shape of the stem is fixed
	assert(not is_valid_recording_name("hypxr-2026081-163301-123.mp4"));
	assert(not is_valid_recording_name("hypxr-20260814-16330a-123.mp4"));
	assert(not is_valid_recording_name("hypxr-20260814-163301-123-.mp4"));
	assert(not is_valid_recording_name("hypxr-20260814-163301-123-12345.mp4"));
	assert(not is_valid_recording_name("hypxr-20260814-163301-123.mkv"));
	assert(not is_valid_recording_name("Hypxr-20260814-163301-123.mp4"));
	assert(not is_valid_recording_name("hypxr-20260814-163301-123.mp4 "));
	assert(not is_valid_recording_name(" hypxr-20260814-163301-123.mp4"));

	// Sidecar derivation
	assert(recording_sidecar_name("hypxr-20260814-163301-123.mp4") == "hypxr-20260814-163301-123.json");
	assert(recording_sidecar_name("hypxr-20260814-163301-123-2.mp4") == "hypxr-20260814-163301-123-2.json");
	assert(recording_sidecar_name("hypxr-20260814-163301-123.json").empty());
	assert(recording_sidecar_name("../evil.mp4").empty());

	// The names a device-side take produces
	assert(is_valid_recording_name("hypxrtake-20260817-101112-004-cameras.jsonl"));
	assert(is_valid_recording_name("hypxrtake-20260817-101112-004-mic.wav"));
	assert(is_valid_recording_name("hypxrtake-20260817-101112-004-mic.json"));
	assert(is_valid_recording_name("cameras/hypxrtake-20260817-101112-004-camL.mp4"));
	assert(is_valid_recording_name("cameras/hypxrtake-20260817-101112-004-camR.mp4"));
	assert(is_valid_recording_name("hypxrtake-20260817-101112-004-7-mic.wav"));
	assert(is_valid_recording_name("cameras/hypxrtake-20260817-101112-004-7-camL.mp4"));

	assert(is_take_file_name("hypxrtake-20260817-101112-004-cameras.jsonl"));
	assert(is_take_file_name("cameras/hypxrtake-20260817-101112-004-camR.mp4"));
	assert(not is_take_file_name("hypxr-20260814-163301-123.mp4"));
	assert(not is_take_file_name("cameras/hypxrtake-20260817-101112-004-camX.mp4"));

	// A take's camera video has no sidecar of its own: its metadata lives in
	// the take's shared JSONL, and asking for a per-file one would name a file
	// that does not exist.
	assert(recording_sidecar_name("cameras/hypxrtake-20260817-101112-004-camL.mp4").empty());

	// An in-progress take is not pullable either
	assert(not is_valid_recording_name("cameras/hypxrtake-20260817-101112-004-camL.mp4.partial"));
	assert(not is_valid_recording_name("hypxrtake-20260817-101112-004-cameras.jsonl.partial"));
	assert(not is_valid_recording_name("hypxrtake-20260817-101112-004-mic.wav.partial"));

	// The camera subdirectory is a fixed literal, not "any one component", and
	// it is the only place a separator may appear
	assert(not is_valid_recording_name("cameras/hypxr-20260814-163301-123.mp4"));
	assert(not is_valid_recording_name("cameras/hypxrtake-20260817-101112-004-cameras.jsonl"));
	assert(not is_valid_recording_name("cameras/hypxrtake-20260817-101112-004-mic.wav"));
	assert(not is_valid_recording_name("hypxrtake-20260817-101112-004-camL.mp4"));
	assert(not is_valid_recording_name("Cameras/hypxrtake-20260817-101112-004-camL.mp4"));
	assert(not is_valid_recording_name("cameras//hypxrtake-20260817-101112-004-camL.mp4"));
	assert(not is_valid_recording_name("cameras/../hypxrtake-20260817-101112-004-camL.mp4"));
	assert(not is_valid_recording_name("cameras/sub/hypxrtake-20260817-101112-004-camL.mp4"));
	assert(not is_valid_recording_name("/cameras/hypxrtake-20260817-101112-004-camL.mp4"));
	assert(not is_valid_recording_name("cameras/"));
	assert(not is_valid_recording_name("cameras"));

	// The take stem is as fixed as the recording stem
	assert(not is_valid_recording_name("hypxrtake-2026081-101112-004-mic.wav"));
	assert(not is_valid_recording_name("hypxrtake-20260817-101112-004-mic.flac"));
	assert(not is_valid_recording_name("hypxrtake-20260817-101112-004-cam.mp4"));
	assert(not is_valid_recording_name("cameras/hypxrtake-20260817-101112-004-caml.mp4"));
	assert(not is_valid_recording_name("hypxrtake-20260817-101112-004.mp4"));
	assert(not is_valid_recording_name("hypxrtake-20260817-101112-004-mic.wav "));
}
