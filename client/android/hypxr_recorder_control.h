#pragma once

#include "wivrn_packets.h"

namespace hypxr_recorder_control
{
wivrn::from_headset::recorder_status command(uint64_t request_id, wivrn::recorder_command_kind command);
bool supported();
} // namespace hypxr_recorder_control
