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
}
