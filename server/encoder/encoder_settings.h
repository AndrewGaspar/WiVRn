/*
 * WiVRn VR streaming
 * Copyright (C) 2022  Guillaume Meunier <guillaume.meunier@centraliens.net>
 * Copyright (C) 2022  Patrick Nicolas <patricknicolas@laposte.net>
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

#include "wivrn_packets.h"

#include <map>
#include <optional>
#include <string>

namespace wivrn
{
struct vk_bundle;
class wivrn_session;

struct encoder_settings
{
	uint16_t width;
	uint16_t height;
	video_codec codec; // left, right, alpha
	float fps;
	// encoder identifier, such as nvenc, vaapi or x264
	std::string encoder_name;
	uint64_t bitrate;                           // bit/s
	double bitrate_multiplier;                  // encoder bitrate / global bitrate
	std::map<std::string, std::string> options; // additional encoder-specific configuration
	int bit_depth;
	std::optional<std::string> device;
};

// Lower bound on the quantization parameter, that is, an upper bound on quality, read
// from the `min-qp` key of an encoder's `options` map.
//
// Rate control targets a bitrate with no quality ceiling of any kind, so the controller
// has no reason to ever stop lowering the QP: on content that is already visually
// lossless (a mostly static desktop) it keeps spending the whole budget for no visible
// gain. A QP floor leaves the rate control mode, the VBV and therefore the entire
// latency profile untouched, and merely allows the encoder to undershoot the target
// once the picture is good enough.
//
// 0 disables the floor. Shared by every backend that can express one, so that the one
// key means the same thing whichever encoder is in use.
inline constexpr uint32_t default_min_qp = 18;

uint32_t get_min_qp(const encoder_settings & settings);

std::array<encoder_settings, 3> get_encoder_settings(wivrn::vk_bundle &, wivrn_session &);

void print_encoders(const std::array<wivrn::encoder_settings, 3> & encoders);

} // namespace wivrn
