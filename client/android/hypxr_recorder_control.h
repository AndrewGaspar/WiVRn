#pragma once

#include "wivrn_packets.h"

#include <string>

namespace hypxr_recorder_control
{
wivrn::from_headset::recorder_status command(uint64_t request_id, wivrn::recorder_command_kind command);
bool supported();

// Absolute path of the recorder output directory, empty when this build has no
// recorder. Must be called from a thread with a JNI environment; the result is
// meant to be cached and handed to the transfer worker, which never calls JNI.
std::string output_directory();
} // namespace hypxr_recorder_control
