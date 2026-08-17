#pragma once

#include "wivrn_packets.h"

#include <string>

namespace hypxr_recorder_control
{
// capture is only meaningful for a start command; the Java side clamps it and
// records what it did in the recording's sidecar.
wivrn::from_headset::recorder_status command(uint64_t request_id, wivrn::recorder_command_kind command, const wivrn::recorder_capture_request & capture = {});
bool supported();

// The device-side take: the headset's own passthrough cameras and its raw
// microphone. take is only meaningful for a take_start command.
//
// The camera half runs in the recorder process behind the same private control
// surface as the recording above; the microphone half is a tee of this
// process's own audio callback and is started here, because that is where the
// PCM and the XrTime that stamps it both live.
//
// The status's output field is the take's id -- the name every one of its files
// shares -- not a path.
wivrn::from_headset::recorder_status device_take(uint64_t request_id, wivrn::recorder_command_kind command, const wivrn::recorder_device_take_request & take = {});

// Absolute path of the recorder output directory, empty when this build has no
// recorder. Must be called from a thread with a JNI environment; the result is
// meant to be cached and handed to the transfer worker, which never calls JNI.
std::string output_directory();
} // namespace hypxr_recorder_control
