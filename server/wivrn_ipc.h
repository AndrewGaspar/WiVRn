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
#include "wivrn_sockets.h"

#include <memory>
#include <optional>
#include <stdint.h>
#include <variant>

namespace wivrn
{
class wivrn_connection;
}

extern std::unique_ptr<wivrn::wivrn_connection> connection;

namespace from_monado
{
struct headset_connected
{};

struct headset_disconnected
{};

// Whether the headset is currently on the user's head and displaying the session,
// see wivrn_session::update_wear_state()
struct headset_wear
{
	bool worn;
};

struct server_error
{
	std::string where;
	std::string message;
};

// A recording transfer is still making progress; the main loop uses this to
// re-arm the watchdog of a request that legitimately takes minutes.
struct recorder_pull_progress
{
	uint64_t request_id;
	uint64_t transferred;
	uint64_t total;
};

// A recording transfer finished, for any reason. size is what the driver
// actually wrote to the destination file; headset_size is what the headset says
// the recording is, when it said so at all, which is how the main loop
// recognizes a partial download that can no longer belong to this recording.
struct recorder_pull_result
{
	uint64_t request_id;
	wivrn::recorder_result result;
	std::string detail;
	uint64_t size;
	uint64_t headset_size;
	wivrn::recorder_digest sha256;
	bool digest_valid;
};

using packets = std::variant<
        wivrn::from_headset::headset_info_packet,
        wivrn::from_headset::settings_changed,
        wivrn::from_headset::start_app,
        wivrn::from_headset::stream_tab_changed,
        wivrn::from_headset::battery,
        wivrn::from_headset::recorder_status,
        wivrn::from_headset::recorder_listing,
        recorder_pull_progress,
        recorder_pull_result,
        headset_connected,
        headset_disconnected,
        headset_wear,
        server_error>;
} // namespace from_monado

namespace to_monado
{
struct stop
{};

struct disconnect
{};

struct set_bitrate
{
	uint32_t bitrate_bps;
};

// Pull a recording to destination, a host path the main loop owns. The headset
// is only ever told the bare name; destination never leaves this process pair.
// The driver, not the main loop, decides the pacing: it is the process that
// knows whether video is going out right now.
struct recorder_pull
{
	uint64_t request_id;
	std::string name;
	std::string destination;
	uint64_t offset;
	bool while_streaming;
};

struct recorder_pull_cancel
{
	uint64_t request_id;
};

using packets = std::variant<
        stop,
        disconnect,
        set_bitrate,
        wivrn::to_headset::stream_tab_change,
        wivrn::to_headset::recorder_control,
        wivrn::to_headset::recorder_list,
        recorder_pull,
        recorder_pull_cancel>;
} // namespace to_monado

extern std::optional<wivrn::typed_socket<wivrn::UnixDatagram, to_monado::packets, from_monado::packets>> wivrn_ipc_socket_monado;

std::optional<to_monado::packets> receive_from_main();
template <typename T>
void send_to_main(T packet)
{
	wivrn_ipc_socket_monado->send(std::move(packet));
}

void init_cleanup_functions();
void add_cleanup_function(void (*callback)(uintptr_t), uintptr_t userdata);
void remove_cleanup_function(void (*callback)(uintptr_t), uintptr_t userdata);
void run_cleanup_functions();
