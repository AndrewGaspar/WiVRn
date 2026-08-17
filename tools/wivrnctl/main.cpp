/*
 * WiVRn VR streaming
 * Copyright (C) 2024  Patrick Nicolas <patricknicolas@laposte.net>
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

#include "hypxr_recording_name.h"
#include "hypxr_take_bundle.h"

#include <CLI/CLI.hpp>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>
#include <systemd/sd-bus.h>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

struct deleter
{
	void operator()(sd_bus * p)
	{
		sd_bus_unref(p);
	}
	void operator()(sd_bus_message * p)
	{
		sd_bus_message_unref(p);
	}
};

struct headset
{
	std::string name;
	std::string public_key;
	std::optional<std::chrono::system_clock::time_point> last_connection;
};

using sd_bus_ptr = std::unique_ptr<sd_bus, deleter>;
using sd_bus_message_ptr = std::unique_ptr<sd_bus_message, deleter>;

const char * destination = "io.github.wivrn.Server";
const char * path = "/io/github/wivrn/Server";
const char * interface = "io.github.wivrn.Server";

sd_bus_ptr get_user_bus()
{
	sd_bus * bus = nullptr;
	int ret = sd_bus_open_user(&bus);
	if (ret < 0)
		throw std::runtime_error(std::string("failed to connect to dbus: ") + strerror(-ret));

	return sd_bus_ptr(bus);
}

// A failed call, with the error name kept as well as the message. The name is
// what tells "no headset" apart from "the wearer said no", and a take that has
// to explain why it is recording less than it was asked for has to be able to
// tell them apart.
struct dbus_error : std::runtime_error
{
	std::string name;

	dbus_error(std::string error_name, const std::string & message) :
	        std::runtime_error(message), name(std::move(error_name)) {}
};

template <typename... Args>
sd_bus_message_ptr call_method(const sd_bus_ptr & bus, const char * member, const char * signature, Args &&... args)
{
	sd_bus_error error = SD_BUS_ERROR_NULL;
	sd_bus_message * msg = nullptr;
	int ret = sd_bus_call_method(bus.get(), destination, path, interface, member, &error, &msg, signature, std::forward<Args>(args)...);
	if (ret < 0)
	{
		dbus_error e(error.name ? error.name : "",
		             std::string("call to ") + member + " failed: " + (error.message ? error.message : strerror(-ret)));
		sd_bus_error_free(&error);
		throw e;
	}
	return sd_bus_message_ptr(msg);
}

// Same, for a call that legitimately runs for as long as a file transfer takes.
// The server drops the request itself if the transfer stalls, so the caller only
// needs a timeout large enough not to be the one that gives up first.
template <typename... Args>
sd_bus_message_ptr call_slow_method(const sd_bus_ptr & bus, uint64_t timeout_usec, const char * member, const char * signature, Args &&... args)
{
	sd_bus_message * raw = nullptr;
	int ret = sd_bus_message_new_method_call(bus.get(), &raw, destination, path, interface, member);
	if (ret < 0)
		throw std::system_error(-ret, std::system_category(), std::string("cannot build a call to ") + member);
	sd_bus_message_ptr msg(raw);

	if (signature and *signature)
	{
		ret = sd_bus_message_append(msg.get(), signature, std::forward<Args>(args)...);
		if (ret < 0)
			throw std::system_error(-ret, std::system_category(), std::string("cannot build a call to ") + member);
	}

	sd_bus_error error = SD_BUS_ERROR_NULL;
	sd_bus_message * reply = nullptr;
	ret = sd_bus_call(bus.get(), msg.get(), timeout_usec, &error, &reply);
	if (ret < 0)
	{
		dbus_error e(error.name ? error.name : "",
		             std::string("call to ") + member + " failed: " + (error.message ? error.message : strerror(-ret)));
		sd_bus_error_free(&error);
		throw e;
	}
	return sd_bus_message_ptr(reply);
}

sd_bus_message_ptr get_property(const sd_bus_ptr & bus, const char * member, const char * signature)
{
	sd_bus_error error = SD_BUS_ERROR_NULL;
	sd_bus_message * msg = nullptr;
	int ret = sd_bus_get_property(bus.get(), destination, path, interface, member, &error, &msg, signature);
	if (ret < 0)
	{
		std::runtime_error e(std::string("read property ") + member + " failed: " + error.message);
		sd_bus_error_free(&error);
		throw e;
	}
	return sd_bus_message_ptr(msg);
}

std::string get_property_string(const sd_bus_ptr & bus, const char * member)
{
	sd_bus_error error = SD_BUS_ERROR_NULL;
	char * val;
	int ret = sd_bus_get_property_string(bus.get(), destination, path, interface, member, &error, &val);
	if (ret < 0)
	{
		std::runtime_error e(std::string("read property ") + member + " failed: " + error.message);
		sd_bus_error_free(&error);
		throw e;
	}
	std::string res(val);
	free(val);
	return res;
}

bool get_property_bool(const sd_bus_ptr & bus, const char * member)
{
	auto msg = get_property(bus, member, "b");

	int value = 0;
	int ret = sd_bus_message_read(msg.get(), "b", &value);
	if (ret < 0)
		throw std::system_error(-ret, std::system_category(), std::string("read property ") + member + " failed");
	return value != 0;
}

template <typename... Args>
void set_property(const sd_bus_ptr & bus, const char * member, const char * signature, Args &&... args)
{
	sd_bus_error error = SD_BUS_ERROR_NULL;
	int ret = sd_bus_set_property(bus.get(), destination, path, interface, member, &error, signature, std::forward<Args>(args)...);
	if (ret < 0)
	{
		std::runtime_error e(std::string("read property ") + member + " failed: " + error.message);
		sd_bus_error_free(&error);
		throw e;
	}
}

template <typename Rng, typename value_type = std::remove_cvref_t<decltype(*std::declval<Rng>().begin())>>
void print_table(const std::array<std::string, std::tuple_size_v<value_type>> & header, const Rng & data)
{
	constexpr int Columns = std::tuple_size_v<value_type>;

	std::array<size_t, Columns> column_size{};

	for (auto [size, label]: std::views::zip(column_size, header))
	{
		size = std::max(size, label.size());
	}

	std::vector<std::array<std::string, Columns>> lines;
	for (const auto & line: data)
	{
		std::array<std::string, Columns> & line_str = lines.emplace_back();

		std::apply([&](auto &&... args) {int col = 0; ((line_str[col++] = std::format("{}", args)), ...); }, line);

		for (auto [size, label]: std::views::zip(column_size, line_str))
		{
			size = std::max(size, label.size());
		}
	}

	std::cout << "\033[1m";
	for (auto [size, label]: std::views::zip(column_size, header))
	{
		std::cout << std::left << std::setw(size) << label << " ";
	}
	std::cout << "\033[0m\n";

	for (const auto & line: lines)
	{
		for (auto [size, label]: std::views::zip(column_size, line))
		{
			std::cout << std::left << std::setw(size) << label << " ";
		}
		std::cout << "\n";
	}
}

std::vector<headset> get_keys(const sd_bus_ptr & bus)
{
	auto msg = get_property(bus,
	                        "KnownKeys",
	                        "a(ssx)");

	int ret = sd_bus_message_enter_container(msg.get(), 'a', "(ssx)");
	if (ret < 0)
		throw std::system_error(-ret, std::system_category(), "Failed to get paired headsets");

	std::vector<headset> values;
	while (true)
	{
		char * name;
		char * key;
		int64_t timestamp;
		int ret = sd_bus_message_read(msg.get(), "(ssx)", &name, &key, &timestamp);
		if (ret == 0)
			break;
		if (ret < 0)
			throw std::system_error(-ret, std::system_category(), "Failed to get paired headset details");

		std::optional<std::chrono::system_clock::time_point> last_connection;

		if (timestamp)
			last_connection = std::chrono::system_clock::from_time_t(timestamp);

		values.emplace_back(name, key, last_connection);
	}

	return values;
}

void pair(int duration)
{
	if (duration == 0)
	{
		call_method(get_user_bus(),
		            "DisablePairing",
		            "");
	}
	else
	{
		auto pin_msg = call_method(get_user_bus(),
		                           "EnablePairing",
		                           "i",
		                           duration * 60);

		const char * pin;
		int ret = sd_bus_message_read(pin_msg.get(), "s", &pin);
		if (ret < 0)
			throw std::system_error(-ret, std::system_category(), "Failed to read PIN");

		if (std::string_view(pin) == "")
		{
			std::cout << "Cannot enable pairing while session is active." << pin << std::endl;
			return;
		}

		std::cout << "PIN: " << pin << std::endl;
	}
}

void unpair(size_t headset_id)
{
	auto bus = get_user_bus();
	auto values = get_keys(bus);

	if (headset_id < 1 or headset_id > values.size())
		throw std::runtime_error(std::format("Invalid headset number: {}", headset_id));

	call_method(bus, "RevokeKey", "s", values.at(headset_id - 1).public_key.c_str());
}

void tab(std::string tab_name)
{
	auto bus = get_user_bus();
	if (tab_name.empty())
	{
		auto val = get_property_string(bus, "ClientTab");
		if (val.empty())
			std::cout << "<No tab>" << std::endl;
		else
			std::cout << val << std::endl;
	}
	else
	{
		call_method(bus, "SetClientTab", "s", tab_name.c_str());
	}
}

template <typename T, typename U>
auto member(T U::* x)
{
	return std::views::transform([x](const auto & y) { return y.*x; });
}

std::string relative_timestamp(std::optional<std::chrono::system_clock::time_point> t)
{
	static const auto now = std::chrono::system_clock::now();

	if (!t)
		return "Unknown";

	auto how_long_ago = std::chrono::duration_cast<std::chrono::seconds>(now - *t).count();

	if (how_long_ago < 0)
		return std::format("{}", *t);

	if (how_long_ago < 2 * 60)
		return std::format("{} seconds ago", how_long_ago);

	if (how_long_ago < 2 * 3600)
		return std::format("{:.0f} minutes ago", how_long_ago / 60.);

	if (how_long_ago < 2 * 86400)
		return std::format("{:.0f} hours ago", how_long_ago / 3600.);

	return std::format("{:.0f} days ago", how_long_ago / 86400.);
}

void list_paired(bool show_keys)
{
	auto values = get_keys(get_user_bus());

	if (values.empty())
	{
		std::cout << "No paired headset" << std::endl;
	}
	else
	{
		if (show_keys)
			print_table({"", "Headset name", "Last connection", "Public key"},
			            std::views::zip(std::views::iota(1),
			                            values | member(&headset::name),
			                            values | std::views::transform([](const headset & h) { return relative_timestamp(h.last_connection); }),
			                            values | member(&headset::public_key)));
		else
			print_table({"", "Headset name", "Last connection"},
			            std::views::zip(std::views::iota(1),
			                            values | member(&headset::name),
			                            values | std::views::transform([](const headset & h) { return relative_timestamp(h.last_connection); })));
	}
}

void rename(size_t headset_id, const std::string & headset_name)
{
	auto bus = get_user_bus();
	auto values = get_keys(bus);

	if (headset_id < 1 or headset_id > values.size())
		throw std::runtime_error(std::format("Invalid headset number: {}", headset_id));

	call_method(bus, "RenameKey", "ss", values.at(headset_id - 1).public_key.c_str(), headset_name.c_str());
}

void stop_server()
{
	call_method(get_user_bus(), "Quit", "");
}

void disconnect()
{
	call_method(get_user_bus(), "Disconnect", "");
}

struct recorder_response
{
	std::string state;
	std::string detail;
	std::string output;
};

// What the caller asked the headset to capture. Zero is "whatever the APK was
// built with"; the headset clamps anything else to its own bounds and reports
// the outcome in the recording's sidecar, not in this call's answer.
struct recorder_capture_options
{
	uint32_t max_width_px = 0;
	uint32_t fps = 0;
	uint32_t bitrate_bps = 0;

	bool empty() const
	{
		return max_width_px == 0 and fps == 0 and bitrate_bps == 0;
	}
};

recorder_response recorder_command(const sd_bus_ptr & bus, const char * command, const recorder_capture_options & capture = {})
{
	auto response = call_method(bus, "RecorderCommand", "suuu", command, capture.max_width_px, capture.fps, capture.bitrate_bps);

	const char * state;
	const char * detail;
	const char * output;
	int ret = sd_bus_message_read(response.get(), "sss", &state, &detail, &output);
	if (ret < 0)
		throw std::system_error(-ret, std::system_category(), "failed to read recorder response");

	return {state, detail, output};
}

void recorder(const char * command, const recorder_capture_options & capture = {})
{
	auto bus = get_user_bus();
	auto response = recorder_command(bus, command, capture);

	if (not capture.empty())
	{
		std::cout << "requested capture:";
		if (capture.max_width_px)
			std::cout << " width<=" << capture.max_width_px << "px";
		if (capture.fps)
			std::cout << " " << capture.fps << "fps";
		if (capture.bitrate_bps)
			std::cout << " " << capture.bitrate_bps << "bps";
		std::cout << " (the headset clamps these; the recording's .json sidecar has the effective values)" << std::endl;
	}

	// Stopping is asynchronous: the muxer is still finishing and the capture
	// still carries its ".partial" name. Wait for the recorder to settle so the
	// path reported here is the file that ends up on the headset.
	if (std::string_view(command) == "stop")
	{
		using namespace std::chrono_literals;
		constexpr auto poll_interval = 200ms;
		constexpr int poll_attempts = 50;

		for (int i = 0; i < poll_attempts and response.state == "stopping"; ++i)
		{
			std::this_thread::sleep_for(poll_interval);
			response = recorder_command(bus, "status");
		}

		if (response.state == "stopping")
			std::cerr << "the recorder is still finalizing; run 'wivrnctl recorder status' for the final file" << std::endl;
	}

	if (std::string_view(command) == "start" and response.state == "requesting_consent")
		std::cout << "waiting for headset consent" << std::endl;
	else
		std::cout << response.state << std::endl;

	if (not response.detail.empty())
		std::cout << response.detail << std::endl;
	if (not response.output.empty())
		std::cout << "output: " << response.output << std::endl;
}

struct take_response
{
	std::string state;
	std::string detail;
	std::string path;
	uint64_t frames = 0;
	uint64_t frames_dropped = 0;
};

take_response take_command(const sd_bus_ptr & bus,
                           const char * command,
                           const std::string & output,
                           uint32_t overlay_hz,
                           const std::string & encoder)
{
	auto response = call_method(bus, "TakeCommand", "ssus", command, output.c_str(), overlay_hz, encoder.c_str());

	const char * state;
	const char * detail;
	const char * path;
	uint64_t frames;
	uint64_t frames_dropped;
	int ret = sd_bus_message_read(response.get(), "ssstt", &state, &detail, &path, &frames, &frames_dropped);
	if (ret < 0)
		throw std::system_error(-ret, std::system_category(), "failed to read take response");

	return {state, detail, path, frames, frames_dropped};
}

void print_take_report(const take_response & response, bool with_frames)
{
	std::cout << response.state << std::endl;
	if (not response.detail.empty())
		std::cout << response.detail << std::endl;
	if (not response.path.empty())
		std::cout << "bundle: " << response.path << std::endl;
	if (with_frames and response.frames)
		std::cout << response.frames << " composited frames, "
		          << response.frames_dropped << " without video" << std::endl;
}

// What the caller asked a device-side take to record. Zero size is "the
// headset's own default"; the headset picks the closest size the OS offers that
// does not exceed the request and writes both numbers into the take's JSONL
// header, so a successful call is not evidence that a size was granted.
struct device_take_options
{
	bool cameras = false;
	bool mic = false;
	uint32_t camera_width = 0;
	uint32_t camera_height = 0;
	std::string camera_size;

	bool empty() const
	{
		return not cameras and not mic and camera_width == 0 and camera_height == 0;
	}
};

// "1280x960", and nothing else: a size the headset cannot read is better
// refused here than silently turned into a default.
void parse_camera_size(device_take_options & options)
{
	if (options.camera_size.empty())
		return;

	const auto separator = options.camera_size.find('x');
	if (separator == std::string::npos or separator == 0 or separator + 1 >= options.camera_size.size())
		throw std::runtime_error("--camera-size must look like 1280x960");

	auto number = [&](const std::string & text) {
		if (text.find_first_not_of("0123456789") != std::string::npos)
			throw std::runtime_error("--camera-size must look like 1280x960");
		try
		{
			unsigned long value = std::stoul(text);
			if (value == 0 or value > 0xffffffff)
				throw std::out_of_range("size");
			return uint32_t(value);
		}
		catch (const std::exception &)
		{
			throw std::runtime_error("--camera-size is out of range");
		}
	};

	options.camera_width = number(options.camera_size.substr(0, separator));
	options.camera_height = number(options.camera_size.substr(separator + 1));
}

struct device_take_response
{
	std::string state;
	std::string detail;
	// The take id the headset chose. It names every file the take writes, so
	// this is what makes the two halves joinable later.
	std::string output;
};

device_take_response device_take_command(const sd_bus_ptr & bus, const char * command, const device_take_options & options)
{
	auto response = call_method(bus, "RecorderDeviceTake", "sbbuu", command,
	                            int(options.cameras), int(options.mic),
	                            options.camera_width, options.camera_height);

	const char * state;
	const char * detail;
	const char * output;
	int ret = sd_bus_message_read(response.get(), "sss", &state, &detail, &output);
	if (ret < 0)
		throw std::system_error(-ret, std::system_category(), "failed to read take response");

	return {state, detail, output};
}

// The headset's own word about what it granted, printed for the low-level verb
// and for the device half of a unified take alike.
void print_device_take(const device_take_options & options, const device_take_response & response)
{
	if (not options.empty())
	{
		std::cout << "requested take:";
		if (options.cameras)
			std::cout << " cameras";
		if (options.mic)
			std::cout << " mic";
		if (options.camera_width)
			std::cout << " " << options.camera_width << "x" << options.camera_height;
		std::cout << " (the headset grants what it can; the take's -cameras.jsonl header has the effective values)" << std::endl;
	}

	std::cout << response.state << std::endl;
	if (not response.detail.empty())
		std::cout << response.detail << std::endl;
	if (not response.output.empty())
		std::cout << "take: " << response.output << std::endl;
}

void device_take(const char * command, device_take_options options = {})
{
	parse_camera_size(options);

	auto bus = get_user_bus();
	print_device_take(options, device_take_command(bus, command, options));
}

struct recording
{
	std::string name;
	uint64_t size;
	int64_t modified;
	bool complete;
};

std::vector<recording> get_recordings(const sd_bus_ptr & bus)
{
	auto msg = call_method(bus, "RecorderList", "");

	int ret = sd_bus_message_enter_container(msg.get(), 'a', "(stxb)");
	if (ret < 0)
		throw std::system_error(-ret, std::system_category(), "Failed to read the recording list");

	std::vector<recording> values;
	while (true)
	{
		char * name;
		uint64_t size;
		int64_t modified;
		int complete;
		ret = sd_bus_message_read(msg.get(), "(stxb)", &name, &size, &modified, &complete);
		if (ret == 0)
			break;
		if (ret < 0)
			throw std::system_error(-ret, std::system_category(), "Failed to read a recording entry");

		values.emplace_back(name, size, modified, complete != 0);
	}

	return values;
}

std::string format_size(uint64_t bytes)
{
	static const char * units[] = {"B", "KiB", "MiB", "GiB", "TiB"};

	double value = double(bytes);
	size_t unit = 0;
	while (value >= 1024 and unit + 1 < std::size(units))
	{
		value /= 1024;
		++unit;
	}

	if (unit == 0)
		return std::format("{} {}", bytes, units[unit]);
	return std::format("{:.1f} {}", value, units[unit]);
}

std::string format_timestamp(int64_t seconds)
{
	if (seconds == 0)
		return "Unknown";

	std::time_t time = std::time_t(seconds);
	std::tm local{};
	localtime_r(&time, &local);

	char buffer[32];
	if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &local) == 0)
		return "Unknown";
	return buffer;
}

void recorder_list()
{
	auto values = get_recordings(get_user_bus());

	if (values.empty())
	{
		std::cout << "No recording on the headset" << std::endl;
		return;
	}

	std::vector<std::tuple<std::string, std::string, std::string, std::string>> rows;
	for (const auto & value: values)
		rows.emplace_back(value.name, format_size(value.size), format_timestamp(value.modified), value.complete ? "complete" : "in progress");

	print_table({"Recording", "Size", "Modified", "State"}, rows);
}

std::filesystem::path default_output_directory()
{
	const char * home = getenv("HOME");
	if (not home or not *home)
		throw std::runtime_error("cannot determine the default output directory, pass --out");

	return std::filesystem::path(home) / "Videos";
}

// A transfer is bounded by the server's stall timeout, not by this one
constexpr uint64_t pull_timeout_usec = uint64_t(24) * 3600 * 1000000;

uint64_t pull_one(const sd_bus_ptr & bus, const std::string & name, const std::string & directory, bool while_streaming)
{
	auto response = call_slow_method(bus, pull_timeout_usec, "RecorderPull", "ssb", name.c_str(), directory.c_str(), int(while_streaming));

	const char * output;
	uint64_t size;
	const char * sha256;
	int ret = sd_bus_message_read(response.get(), "sts", &output, &size, &sha256);
	if (ret < 0)
		throw std::system_error(-ret, std::system_category(), "failed to read the transfer result");

	std::cout << "pulled " << format_size(size) << " to " << output << std::endl;
	std::cout << "sha256: " << sha256 << std::endl;
	return size;
}

void recorder_pull(std::string name, bool latest, std::string directory, bool while_streaming)
{
	if (name.empty() and not latest)
		throw std::runtime_error("give a recording name, or --latest");

	auto bus = get_user_bus();

	if (directory.empty())
		directory = default_output_directory().string();

	auto recordings = get_recordings(bus);
	if (latest)
	{
		const recording * newest = nullptr;
		for (const auto & value: recordings)
		{
			if (not value.complete)
				continue;
			// A take is several files that belong together; "the latest one"
			// is not a thing anybody means by it. Name them explicitly, or
			// let 'take stop' join them into a bundle.
			if (wivrn::is_take_file_name(value.name))
				continue;
			if (not newest or std::tie(value.modified, value.name) > std::tie(newest->modified, newest->name))
				newest = &value;
		}

		if (not newest)
			throw std::runtime_error("no finished recording on the headset");
		name = newest->name;
	}

	auto entry = std::ranges::find_if(recordings, [&](const recording & value) { return value.name == name; });
	if (entry == recordings.end())
		throw std::runtime_error("no recording named " + name + " on the headset");
	if (not entry->complete)
		throw std::runtime_error(name + " is still being recorded; stop the recorder first");

	std::cout << "pulling " << name << " (" << format_size(entry->size) << ")";
	if (while_streaming)
		std::cout << " at a throttled rate while the session streams";
	std::cout << std::endl;

	pull_one(bus, name, directory, while_streaming);

	// The sidecar is small and only interesting next to its recording. A
	// take's files have none: their metadata is the take's shared record.
	auto sidecar = wivrn::recording_sidecar_name(name);
	if (sidecar.empty())
		return;

	try
	{
		pull_one(bus, sidecar, directory, while_streaming);
	}
	catch (const std::exception & e)
	{
		std::cerr << "sidecar not pulled: " << e.what() << std::endl;
	}
}

// ------------------------------------------------- one take, two machines ---
//
// A full-fidelity take is recorded in two places at once: this host records the
// overlay, the application audio and the telemetry, and the headset records the
// passthrough cameras and the raw microphone. Nobody should have to run both
// and remember which is which, so `take start` starts both, `take stop` stops
// both and transfers the headset's half into the bundle, and `take status`
// answers for both.
//
// The ordering is the whole design, because the failure that matters is the
// host dying halfway through, and what it leaves behind has to be readable:
//
//   1. `take start` writes the association marker into the bundle before
//      anything can have been transferred. A bundle that knows which device
//      take belongs to it can be finished later; one that does not cannot.
//   2. `take stop` stops the DEVICE half first -- its camera muxers finalize on
//      the headset and take longer than the host's encoders -- then the host
//      half, which writes manifest.json. From that instant the bundle is a
//      valid host-only bundle: manifest present means complete, and the
//      manifest claims no device sources.
//   3. Only then are the device files transferred in. Each one lands under a
//      hidden ".<name>.part" and is renamed only after its checksum matches, so
//      a half-transferred file is never visible under a name anything discovers
//      by.
//   4. The manifest is rewritten LAST, to a temporary and renamed over, and
//      only ever gains sources. So a manifest can never claim a file that is
//      not there. It can lag behind one that is -- a crash between the rename
//      and the rewrite leaves files nothing claims -- and `take join` heals
//      exactly that, by re-running the join over a bundle that already has
//      most of it.

// A device-side take is stopping when its own muxers are still finishing.
// Same shape as the recorder's wait, and the same reason.
device_take_response wait_for_device_take(const sd_bus_ptr & bus, device_take_response response)
{
	using namespace std::chrono_literals;
	constexpr auto poll_interval = 200ms;
	constexpr int poll_attempts = 150; // 30 s, as for the host half

	for (int i = 0; i < poll_attempts and response.state == "stopping"; ++i)
	{
		std::this_thread::sleep_for(poll_interval);
		response = device_take_command(bus, "status", {});
	}
	return response;
}

std::filesystem::path association_path(const std::filesystem::path & bundle)
{
	return bundle / std::string(wivrn::take_device_association_filename);
}

// Written to a temporary and renamed, like everything else that says something
// about a bundle: a marker that was half written is a marker that lies.
bool write_association(const std::filesystem::path & bundle, const wivrn::take_device_association & association)
{
	const auto destination = association_path(bundle);
	const auto temporary = std::filesystem::path(destination.string() + ".new");

	{
		std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
		out << to_json(association);
		out.flush();
		if (not out)
			return false;
	}

	std::error_code ec;
	std::filesystem::rename(temporary, destination, ec);
	return not ec;
}

std::optional<wivrn::take_device_association> read_association(const std::filesystem::path & bundle)
{
	std::ifstream in(association_path(bundle), std::ios::binary);
	if (not in)
		return std::nullopt;

	const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
	return wivrn::parse_take_device_association(text);
}

std::string requested_sources(const wivrn::take_device_association & association)
{
	if (association.cameras and association.mic)
		return "passthrough cameras and the microphone";
	if (association.cameras)
		return "the passthrough cameras";
	if (association.mic)
		return "the microphone";
	return "nothing";
}

// Unmissable, on stderr, and never fatal: a take that could not film the room
// is still a take, and the host half is already recording by the time this is
// printed.
void warn_loudly(const std::vector<std::string> & lines)
{
	static constexpr std::string_view rule = "!! ==================================================================";

	std::cerr << std::endl
	          << rule << std::endl;
	for (const auto & line: lines)
		std::cerr << "!! " << line << std::endl;
	std::cerr << rule << std::endl
	          << std::endl;
}

// Which of the three things went wrong, in the words somebody can act on. The
// D-Bus error name is what separates them; the message alone does not.
std::string device_take_refusal(const std::exception & e)
{
	const auto * error = dynamic_cast<const dbus_error *>(&e);
	const std::string name = error ? error->name : "";

	if (name == "io.github.wivrn.Server.RecorderUnavailable")
		return "no headset: nothing is connected to record the room with";
	if (name == "io.github.wivrn.Server.RecorderDisconnected")
		return "the headset disconnected while the request was in flight";
	if (name == "io.github.wivrn.Server.RecorderUnsupported")
		return "the connected headset's app cannot record a device-side take";
	if (name == "io.github.wivrn.Server.RecorderEncryptionRequired")
		return "recorder control needs an encrypted headset connection";
	if (name == "io.github.wivrn.Server.RecorderRejected")
		return "the headset refused the take: camera permission not granted, or a take is already running";
	if (name == "io.github.wivrn.Server.RecorderTimeout")
		return "the headset did not answer in time";
	return "the device-side take was refused";
}

void warn_device_half_did_not_start(const wivrn::take_device_association & association)
{
	warn_loudly({"WARNING: this take will not include the headset's own sources.",
	             "",
	             "  requested:  " + requested_sources(association),
	             "  did not start: the device-side take",
	             "  because:    " + association.detail,
	             "",
	             "The host half IS recording: overlay, application audio and",
	             "telemetry. It will NOT include the passthrough cameras or the",
	             "microphone, and no amount of stopping it later will add them.",
	             "The bundle's manifest will say sources.cameras=false,",
	             "sources.mic=false and carry a note saying why."});
}

// The names this take's files would have, in the order they are worth
// transferring: the small records first, so an interrupted join still leaves
// the timeline behind and only the video has to be fetched again.
std::vector<std::string> device_take_pull_order(const wivrn::take_device_files & files)
{
	return {files.cameras_record, files.mic_audio, files.mic_sidecar, files.camera_left, files.camera_right};
}

// Rewrites the bundle's manifest so that it describes the device half too.
// Last, always: this is the moment the bundle starts claiming those files.
bool rewrite_manifest(const std::filesystem::path & bundle, const wivrn::take_join_result & result)
{
	const auto manifest = bundle / "manifest.json";

	std::ifstream in(manifest, std::ios::binary);
	if (not in)
	{
		std::cerr << "the bundle has no manifest.json, so the host half never finished; "
		             "the device files were joined into it anyway, and nothing claims them"
		          << std::endl;
		return false;
	}
	const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
	in.close();

	const auto joined = wivrn::take_manifest_joined(text, result);
	if (not joined)
	{
		std::cerr << "manifest.json is not one this build wrote, so it was left alone; "
		             "the device files are in the bundle but the manifest does not claim them"
		          << std::endl;
		return false;
	}

	const auto temporary = bundle / ".manifest.json.new";
	{
		std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
		out << *joined;
		out.flush();
		if (not out)
		{
			std::cerr << "cannot write " << temporary.string() << std::endl;
			return false;
		}
	}

	std::error_code ec;
	std::filesystem::rename(temporary, manifest, ec);
	if (ec)
	{
		std::cerr << "cannot replace " << manifest.string() << ": " << ec.message() << std::endl;
		return false;
	}
	return true;
}

// Transfers the files of one device take into a bundle. Small records first,
// so an interrupted transfer still leaves the timeline behind and only the
// video has to be fetched again. Returns false when something was left on the
// headset, which is what makes the join worth running again.
bool transfer_device_take(const sd_bus_ptr & bus,
                          const std::filesystem::path & bundle,
                          const wivrn::take_device_association & association,
                          const wivrn::take_device_files & files,
                          wivrn::take_join_result & result)
{
	std::vector<recording> listing;
	try
	{
		listing = get_recordings(bus);
	}
	catch (const std::exception & e)
	{
		// Without the listing there is nothing to say about which files
		// exist, so nothing is claimed about them either.
		result.notes.push_back("device take " + association.device_take_id +
		                       " could not be listed on the headset: " + e.what());
		std::cerr << "cannot list the headset's recordings: " << e.what() << std::endl;
		return false;
	}

	// A pull runs at full speed only when nothing else needs the radio. While
	// a session is up it is deliberately throttled, and somebody watching a
	// slow transfer should be told which of the two this is.
	bool streaming = false;
	try
	{
		streaming = get_property_bool(bus, "HeadsetConnected");
	}
	catch (const std::exception &)
	{
	}
	bool said_why_it_is_slow = false;

	bool complete = true;
	bool any_camera_file = false;
	bool any_mic_file = false;

	for (const auto & name: device_take_pull_order(files))
	{
		const bool camera_file = name == files.cameras_record or name == files.camera_left or name == files.camera_right;

		const auto landed = [&]() {
			result.joined.push_back(name);
			any_camera_file = any_camera_file or camera_file;
			any_mic_file = any_mic_file or (name == files.mic_audio);
		};

		// Already here: an earlier join got this far. The server would
		// refuse to overwrite it anyway, and counting it is what lets a
		// repeated join finish rather than start again.
		if (std::filesystem::exists(bundle / name))
		{
			std::cout << name << " is already in the bundle" << std::endl;
			landed();
			continue;
		}

		const auto entry = std::ranges::find_if(listing, [&](const recording & value) { return value.name == name; });
		if (entry == listing.end())
			continue; // the headset never wrote it; accounted for below
		if (not entry->complete)
		{
			result.notes.push_back(name + " is still being written on the headset and was not joined");
			std::cerr << name << " is still being written on the headset; not joined" << std::endl;
			complete = false;
			continue;
		}

		if (streaming and not std::exchange(said_why_it_is_slow, true))
			std::cout << "the session is still streaming, so the transfer is throttled to leave airtime "
			             "for video; disconnect first, then 'wivrnctl take join', for a full-speed one"
			          << std::endl;

		// There is no progress signal to relay: the transfer is one
		// synchronous call and the headset reports progress only to the
		// server's stall timer. Say how big it is, so the wait is expected.
		std::cout << "pulling " << name << " (" << format_size(entry->size) << ")" << std::endl;
		try
		{
			pull_one(bus, name, bundle.string(), streaming);
			landed();
		}
		catch (const std::exception & e)
		{
			result.notes.push_back(name + " could not be transferred from the headset: " + e.what());
			std::cerr << "not joined: " << name << ": " << e.what() << std::endl;
			complete = false;
		}
	}

	// A source that was asked for and produced no files at all is a different
	// failure from one whose transfer broke, and the manifest has to be able
	// to tell them apart. It also leaves the join unfinished rather than
	// finished-with-nothing: a file the headset has not renamed out of
	// ".partial" yet is indistinguishable from one it never wrote, and
	// declaring the bundle done is the one of the two answers that cannot be
	// taken back.
	if (association.cameras and not any_camera_file)
	{
		result.notes.push_back("device take " + association.device_take_id +
		                       " has no camera files on the headset; the cameras never recorded");
		complete = false;
	}
	if (association.mic and not any_mic_file)
	{
		result.notes.push_back("device take " + association.device_take_id +
		                       " has no microphone track on the headset; the microphone never recorded");
		complete = false;
	}
	return complete;
}

// Joins a bundle's device half into it: the transfer, then -- and only then --
// the manifest. Returns false when the bundle is worth joining again.
bool join_device_take(const sd_bus_ptr & bus,
                      const std::filesystem::path & bundle,
                      wivrn::take_device_association association,
                      bool pull)
{
	wivrn::take_join_result result;
	result.device_take_id = association.device_take_id;
	bool complete = true;

	if (association.device_take_id.empty())
	{
		// Nothing was ever recorded to join. The note is the durable half of
		// the warning `take start` already shouted, and it is why the
		// manifest is still rewritten in this case.
		result.notes.push_back("the device-side take (" + requested_sources(association) +
		                       ") was requested but never started: " + association.detail);
	}
	else if (not pull)
	{
		std::cout << "not transferring device take " << association.device_take_id
		          << "; join it later with 'wivrnctl take join " << bundle.string() << "'" << std::endl;
		return false;
	}
	else if (const auto files = wivrn::take_device_file_names(association.device_take_id))
	{
		complete = transfer_device_take(bus, bundle, association, *files, result);
	}
	else
	{
		result.notes.push_back("device take " + association.device_take_id +
		                       " has an id no file name can be derived from; nothing was joined");
		complete = false;
	}

	// What the manifest may claim is read off what landed, never off what was
	// asked for.
	wivrn::take_join_sources(result);

	// The last write, and the one that makes the claim.
	const bool rewritten = rewrite_manifest(bundle, result);

	association.joined = complete and rewritten;
	if (not write_association(bundle, association))
		std::cerr << "cannot update " << association_path(bundle).string() << std::endl;

	if (rewritten and not result.joined.empty())
		std::cout << "joined into the bundle: " << result.joined.size() << " file"
		          << (result.joined.size() == 1 ? "" : "s")
		          << ", sources.cameras=" << (result.cameras ? "true" : "false")
		          << " sources.mic=" << (result.mic ? "true" : "false") << std::endl;

	// A take that was asked to film the room and did not is worth saying
	// again, at the end, where somebody who walked away will see it.
	const bool lost_cameras = association.cameras and not result.cameras;
	const bool lost_mic = association.mic and not result.mic;
	if (lost_cameras or lost_mic)
	{
		std::vector<std::string> lines{
		        std::string("WARNING: this bundle does not have everything it was asked for."),
		        "",
		        "  requested: " + requested_sources(association),
		        "  in bundle: cameras=" + std::string(result.cameras ? "yes" : "no") +
		                " mic=" + (result.mic ? "yes" : "no"),
		        "",
		        "manifest.json's notes say why. The host half is intact: the",
		        "bundle is a valid take, without the sources listed above."};
		if (not association.joined)
			lines.push_back("Run 'wivrnctl take join " + bundle.string() + "' to try the transfer again.");
		warn_loudly(lines);
	}

	return association.joined;
}

void take_start(const std::string & output,
                uint32_t overlay_hz,
                const std::string & encoder,
                device_take_options device)
{
	// A size the headset could not read is refused before anything starts
	// recording, not after the host half is already running.
	parse_camera_size(device);
	const bool want_device = not device.empty();

	auto bus = get_user_bus();
	auto response = take_command(bus, "start", output, overlay_hz, encoder);
	print_take_report(response, false);

	if (not want_device)
		return;

	if (response.path.empty())
	{
		std::cerr << "the host take reported no bundle, so no device-side take was started" << std::endl;
		return;
	}

	// A start that found a take already running answers with that take's
	// report rather than a new bundle. Its device half is already associated,
	// and replacing the marker would strand the take that is actually
	// recording.
	if (const auto existing = read_association(response.path); existing and not existing->joined)
	{
		std::cerr << "this bundle already has device take " << existing->device_take_id
		          << " associated with it; not starting another" << std::endl;
		return;
	}

	wivrn::take_device_association association{
	        .cameras = device.cameras,
	        .mic = device.mic,
	        .camera_width = device.camera_width,
	        .camera_height = device.camera_height,
	};

	try
	{
		const auto device_response = device_take_command(bus, "start", device);
		association.device_take_id = device_response.output;
		association.state = device_response.state;
		association.detail = device_response.detail;
		if (association.device_take_id.empty())
		{
			association.state = "refused";
			association.detail = "the headset started a take but did not name it, so its files could not be found again";
		}
	}
	catch (const std::exception & e)
	{
		association.state = "refused";
		association.detail = device_take_refusal(e) + " (" + e.what() + ")";
	}

	// Before anything else: the bundle has to know what it is waiting for
	// even if this process dies on the next line.
	if (not write_association(response.path, association))
		std::cerr << "cannot write " << association_path(response.path).string()
		          << "; 'take stop' will not know to join device take '" << association.device_take_id
		          << "', which will have to be stopped with 'take-device stop' and pulled by hand"
		          << std::endl;

	if (association.device_take_id.empty())
	{
		warn_device_half_did_not_start(association);
		return;
	}

	std::cout << "device take: " << association.state << " (" << association.device_take_id << ")" << std::endl;
	if (not association.detail.empty())
		std::cout << association.detail << std::endl;
	if (association.state == "requesting_consent")
		std::cout << "grant the camera permission in the headset; the host half is already recording" << std::endl;
}

void take_stop(bool pull)
{
	auto bus = get_user_bus();

	// Where the bundle is, and what belongs to it, asked before anything is
	// stopped: the association is written inside the bundle, and the device
	// half has to stop first.
	std::optional<wivrn::take_device_association> association;
	std::filesystem::path bundle;
	try
	{
		const auto before = take_command(bus, "status", "", 0, "");
		if (not before.path.empty())
		{
			bundle = before.path;
			association = read_association(bundle);
		}
	}
	catch (const std::exception & e)
	{
		std::cerr << "cannot read the current take: " << e.what() << std::endl;
	}

	// 1. The device half first. Its camera muxers finalize on the headset and
	//    take longer than the host's encoders, and stopping it last would
	//    leave the join waiting on a file that is still being written.
	if (association and not association->joined and not association->device_take_id.empty())
	{
		try
		{
			// Ask before telling. A take the headset has already finished --
			// because the wearer stopped it, or because this bundle is being
			// finished a second time -- does not need stopping again, and
			// saying so is cheaper than a refusal.
			auto device_response = device_take_command(bus, "status", {});
			if (device_response.state != "idle" and device_response.state != "unavailable")
				device_response = wait_for_device_take(bus, device_take_command(bus, "stop", {}));

			std::cout << "device take: " << device_response.state << std::endl;
			if (not device_response.detail.empty())
				std::cout << device_response.detail << std::endl;
			if (device_response.state == "stopping")
				std::cerr << "the device-side take is still finalizing; its files may not be joinable yet" << std::endl;
		}
		catch (const std::exception & e)
		{
			std::cerr << "the device-side take could not be stopped: " << e.what() << std::endl;
		}
	}

	// 2. The host half. Stopping is asynchronous: the encoders are still
	//    muxing and the manifest, which is what makes the bundle complete, has
	//    not been written yet.
	auto response = take_command(bus, "stop", "", 0, "");
	{
		using namespace std::chrono_literals;
		constexpr auto poll_interval = 200ms;
		constexpr int poll_attempts = 150; // 30 s: an eye encoder's queue can be that deep

		for (int i = 0; i < poll_attempts and response.state == "stopping"; ++i)
		{
			std::this_thread::sleep_for(poll_interval);
			response = take_command(bus, "status", "", 0, "");
		}

		if (response.state == "stopping")
			std::cerr << "the take is still finalizing; run 'wivrnctl take status' for the final bundle" << std::endl;
	}
	print_take_report(response, true);

	if (not association)
		return;
	if (association->joined)
		return;
	if (not response.path.empty())
		bundle = response.path;
	if (bundle.empty())
	{
		std::cerr << "the take reported no bundle, so the device half could not be joined" << std::endl;
		return;
	}

	// 3. The join. Everything above this line has already produced a valid
	//    host-only bundle; nothing below it can take that away.
	join_device_take(bus, bundle, *association, pull);
}

void take_status()
{
	auto bus = get_user_bus();
	const auto response = take_command(bus, "status", "", 0, "");

	std::optional<wivrn::take_device_association> association;
	if (not response.path.empty())
		association = read_association(response.path);

	// The first line, before anything else, when this take is not the take
	// that was asked for.
	if (association)
	{
		if (association->device_take_id.empty())
			std::cout << "DEGRADED: host-only -- the device-side take ("
			          << requested_sources(*association) << ") never started" << std::endl;
		else if (not association->joined)
			std::cout << "INCOMPLETE: device take " << association->device_take_id
			          << " belongs to this bundle and is not joined into it yet" << std::endl;
	}

	print_take_report(response, true);

	if (not association)
		return;

	std::cout << std::endl
	          << "device half:" << std::endl;
	std::cout << "  requested: " << requested_sources(*association);
	if (association->camera_width)
		std::cout << " at " << association->camera_width << "x" << association->camera_height;
	std::cout << std::endl;
	if (association->device_take_id.empty())
		std::cout << "  take:      none" << std::endl;
	else
		std::cout << "  take:      " << association->device_take_id
		          << (association->joined ? " (joined)" : " (not joined)") << std::endl;
	if (not association->state.empty())
		std::cout << "  at start:  " << association->state << std::endl;
	if (not association->detail.empty())
		std::cout << "  detail:    " << association->detail << std::endl;

	if (association->device_take_id.empty())
		return;

	// What the headset says right now, which is a different question from
	// what it said when the take was started.
	try
	{
		const auto live = device_take_command(bus, "status", {});
		std::cout << "  headset:   " << live.state;
		if (not live.detail.empty())
			std::cout << " -- " << live.detail;
		std::cout << std::endl;
	}
	catch (const std::exception & e)
	{
		std::cout << "  headset:   unreachable (" << e.what() << ")" << std::endl;
	}
}

void take_join(std::string bundle_path)
{
	auto bus = get_user_bus();

	if (bundle_path.empty())
	{
		const auto response = take_command(bus, "status", "", 0, "");
		bundle_path = response.path;
		if (bundle_path.empty())
			throw std::runtime_error("no take is known; name the bundle directory to join");
	}

	const std::filesystem::path bundle(bundle_path);
	if (not std::filesystem::is_directory(bundle))
		throw std::runtime_error(bundle.string() + " is not a directory");

	const auto association = read_association(bundle);
	if (not association)
		throw std::runtime_error(association_path(bundle).string() +
		                         " is missing or unreadable: this bundle has no device half to join");

	if (association->joined)
	{
		std::cout << "device take " << association->device_take_id << " is already joined into this bundle" << std::endl;
		return;
	}

	join_device_take(bus, bundle, *association, true);
}

int main(int argc, char ** argv)
{
	CLI::App app;

	app.require_subcommand(1);
	app.failure_message(CLI::FailureMessage::help);

	int pairing_duration;
	auto pair_command = app.add_subcommand("pair", "Allow a new headset to connect")
	                            ->callback([&]() { return pair(pairing_duration); });
	auto duration = pair_command
	                        ->add_option("--duration,-d", pairing_duration, "Duration in minutes to allow new connections")
	                        ->transform(CLI::Validator([](std::string & input) {
		                        if (input.starts_with("-"))
			                        throw CLI::ValidationError("duration must be positive");
		                        if (input == "unlimited")
			                        input = "-1";
		                        return "";
	                        },
	                                                   "",
	                                                   ""))
	                        ->default_val(2)
	                        ->option_text("INT|unlimited");

	size_t headset_id;
	auto unpair_command = app.add_subcommand("unpair", "Remove a headset")
	                              ->callback([&]() { return unpair(headset_id); });
	unpair_command->add_option("HEADSET", headset_id, "Headset ID from the list-paired subcommand")->required();

	std::string headset_name;
	auto rename_command = app.add_subcommand("rename", "Rename a headset")
	                              ->callback([&]() { return rename(headset_id, headset_name); });
	rename_command->add_option("HEADSET", headset_id, "Headset ID from the list-paired subcommand")->required();
	rename_command->add_option("NAME", headset_name, "New headset name")->required();

	bool show_keys = false;
	auto list_command = app.add_subcommand("list-paired", "List headsets allowed to connect")
	                            ->callback([&]() { list_paired(show_keys); });

	list_command->add_flag("--keys, -k", show_keys, "Show public keys");

	app.add_subcommand("stop-server", "Stop wivrn-server process")
	        ->callback(stop_server);

	app.add_subcommand("disconnect", "Disconnect headset")
	        ->callback(disconnect);

	auto recorder_command = app.add_subcommand("recorder", "Control the headset recorder");
	recorder_command->require_subcommand(1);

	recorder_capture_options capture;
	auto start_command = recorder_command->add_subcommand("start", "Request a new recording")
	                             ->callback([&]() { recorder("start", capture); });
	start_command->add_option("--width", capture.max_width_px, "Maximum capture width in pixels; the aspect ratio of the headset's capture surface is preserved and it is never upscaled (default: the APK's built-in width)")
	        ->check(CLI::PositiveNumber);
	start_command->add_option("--fps", capture.fps, "Encoder frame rate (default: the APK's built-in rate)")
	        ->check(CLI::PositiveNumber);
	start_command->add_option("--bitrate", capture.bitrate_bps, "Encoder bit rate in bits per second (default: the APK's built-in rate)")
	        ->check(CLI::PositiveNumber);
	recorder_command->add_subcommand("stop", "Stop and finalize the current recording")
	        ->callback([]() { recorder("stop"); });
	recorder_command->add_subcommand("status", "Show recorder state")
	        ->callback([]() { recorder("status"); });

	recorder_command->add_subcommand("list", "List recordings on the headset")
	        ->callback(recorder_list);

	std::string pull_name;
	std::string pull_output;
	bool pull_latest = false;
	bool pull_while_streaming = false;
	auto pull_command = recorder_command->add_subcommand("pull", "Transfer a recording from the headset")
	                            ->callback([&]() { recorder_pull(pull_name, pull_latest, pull_output, pull_while_streaming); });
	pull_command->add_option("[RECORDING]", pull_name, "Recording to transfer, from the list subcommand");
	pull_command->add_flag("--latest", pull_latest, "Transfer the most recent finished recording")
	        ->excludes(pull_command->get_option("[RECORDING]"));
	pull_command->add_option("--out,-o", pull_output, "Directory to write to (default: ~/Videos)");
	pull_command->add_flag("--while-streaming", pull_while_streaming, "Transfer during an active session, throttled to leave airtime for video");

	std::string take_output;
	uint32_t take_overlay_hz = 0;
	std::string take_encoder;
	device_take_options take_device_opts;
	bool take_no_pull = false;
	std::string take_join_bundle;
	auto take_command = app.add_subcommand("take", "Record a .hypxrtake bundle: this host's sources, and the headset's");
	take_command->require_subcommand(1);
	auto take_start_command = take_command->add_subcommand("start", "Start recording overlay, audio, telemetry -- and, with --cameras/--mic, the headset's own sources")
	                                  ->callback([&]() { take_start(take_output, take_overlay_hz, take_encoder, take_device_opts); });
	take_start_command->add_option("--out,-o", take_output, "Directory to write the bundle in (default: ~/Videos)");
	take_start_command->add_option("--overlay-hz", take_overlay_hz, "Overlay capture rate (default: 45)");
	take_start_command->add_option("--encoder", take_encoder, "Overlay encoder: ffv1 (default), png or utvideo");
	take_start_command->add_flag("--cameras", take_device_opts.cameras,
	                             "Also record the headset's passthrough cameras into this bundle (needs the headset camera permission)");
	take_start_command->add_flag("--mic", take_device_opts.mic,
	                             "Also record the headset's raw microphone into this bundle");
	take_start_command->add_option("--camera-size", take_device_opts.camera_size,
	                               "Requested camera size as WxH, for example 1280x960. The headset picks the closest size the OS offers that does not exceed it (default: the headset's own conservative default)");
	auto take_stop_command = take_command->add_subcommand("stop", "Stop both halves, transfer the headset's into the bundle, and finish it")
	                                 ->callback([&]() { take_stop(not take_no_pull); });
	take_stop_command->add_flag("--no-pull", take_no_pull,
	                            "Stop both halves but leave the headset's files on the headset; join them later with 'take join'");
	take_command->add_subcommand("status", "Show what the current or last take did, on both halves")
	        ->callback([&]() { take_status(); });
	auto take_join_command = take_command->add_subcommand("join", "Transfer an associated device-side take into its bundle and finish the manifest")
	                                 ->callback([&]() { take_join(take_join_bundle); });
	take_join_command->add_option("[BUNDLE]", take_join_bundle, "Bundle directory to join into (default: the current or last take's)");

	auto take_device_command = app.add_subcommand("take-device", "Low-level: drive the headset's own take (cameras, microphone) by itself. 'take start --cameras --mic' is the one that makes a bundle");
	take_device_command->require_subcommand(1);

	device_take_options device_opts;
	auto take_device_start = take_device_command->add_subcommand("start", "Start a device-side take")
	                                 ->callback([&]() { device_take("start", device_opts); });
	take_device_start->add_flag("--cameras", device_opts.cameras, "Record both passthrough cameras (needs the headset camera permission)");
	take_device_start->add_flag("--mic", device_opts.mic, "Record the raw microphone");
	take_device_start->add_option("--camera-size", device_opts.camera_size,
	                              "Requested camera size as WxH, for example 1280x960. The headset picks the closest size the OS offers that does not exceed it (default: the headset's own conservative default)");
	take_device_command->add_subcommand("stop", "Stop the device-side take and finalize its files")
	        ->callback([]() { device_take("stop"); });
	take_device_command->add_subcommand("status", "Show what the device-side take is recording, and what it could not")
	        ->callback([]() { device_take("status"); });

	std::string tab_name;
	app.add_subcommand("tab", "Show or set current tab on headset")
	        ->callback([&]() { return tab(tab_name); })
	        ->add_option("[TAB]", tab_name, "Tab to select");

	try
	{
		CLI11_PARSE(app, argc, argv);
	}
	catch (std::exception & e)
	{
		std::cerr << e.what() << std::endl;
		return 1;
	}
}
