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

#include <CLI/CLI.hpp>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <format>
#include <iostream>
#include <ranges>
#include <string>
#include <string_view>
#include <systemd/sd-bus.h>
#include <thread>
#include <tuple>
#include <type_traits>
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

template <typename... Args>
sd_bus_message_ptr call_method(const sd_bus_ptr & bus, const char * member, const char * signature, Args &&... args)
{
	sd_bus_error error = SD_BUS_ERROR_NULL;
	sd_bus_message * msg = nullptr;
	int ret = sd_bus_call_method(bus.get(), destination, path, interface, member, &error, &msg, signature, std::forward<Args>(args)...);
	if (ret < 0)
	{
		std::runtime_error e(std::string("call to ") + member + " failed: " + error.message);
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
		std::runtime_error e(std::string("call to ") + member + " failed: " + (error.message ? error.message : strerror(-ret)));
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

void take(const char * command, const std::string & output, uint32_t overlay_hz, const std::string & encoder)
{
	auto bus = get_user_bus();
	auto response = take_command(bus, command, output, overlay_hz, encoder);

	// Stopping is asynchronous: the encoders are still muxing and the manifest,
	// which is what makes the bundle complete, has not been written yet. Wait
	// for the take to settle so the path reported here is a finished bundle.
	if (std::string_view(command) == "stop")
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

	std::cout << response.state << std::endl;
	if (not response.detail.empty())
		std::cout << response.detail << std::endl;
	if (not response.path.empty())
		std::cout << "bundle: " << response.path << std::endl;
	if (std::string_view(command) != "start" and response.frames)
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

void device_take(const char * command, device_take_options options = {})
{
	parse_camera_size(options);

	auto bus = get_user_bus();
	auto response = call_method(bus, "RecorderDeviceTake", "sbbuu", command,
	                            int(options.cameras), int(options.mic),
	                            options.camera_width, options.camera_height);

	const char * state;
	const char * detail;
	const char * output;
	int ret = sd_bus_message_read(response.get(), "sss", &state, &detail, &output);
	if (ret < 0)
		throw std::system_error(-ret, std::system_category(), "failed to read take response");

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

	std::cout << state << std::endl;
	if (*detail)
		std::cout << detail << std::endl;
	if (*output)
		std::cout << "take: " << output << std::endl;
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

// True for the files a device-side take produces. They are named and pulled
// individually, and none of them has a per-file sidecar.
bool is_take_file(const std::string & name)
{
	return name.starts_with("hypxrtake-") or name.starts_with("cameras/");
}

// The sidecar the recorder writes next to a finished capture
std::string sidecar_of(const std::string & name)
{
	if (not name.ends_with(".mp4") or is_take_file(name))
		return {};
	return name.substr(0, name.size() - 4) + ".json";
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
			// is not a thing anybody means by it. Name them explicitly.
			if (is_take_file(value.name))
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

	// The sidecar is small and only interesting next to its recording
	auto sidecar = sidecar_of(name);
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
	auto take_command = app.add_subcommand("take", "Record a .hypxrtake bundle on this host");
	take_command->require_subcommand(1);
	auto take_start = take_command->add_subcommand("start", "Start recording overlay, audio and telemetry")
	                          ->callback([&]() { take("start", take_output, take_overlay_hz, take_encoder); });
	take_start->add_option("--out,-o", take_output, "Directory to write the bundle in (default: ~/Videos)");
	take_start->add_option("--overlay-hz", take_overlay_hz, "Overlay capture rate (default: 45)");
	take_start->add_option("--encoder", take_encoder, "Overlay encoder: ffv1 (default), png or utvideo");
	take_command->add_subcommand("stop", "Stop the take and finish its bundle")
	        ->callback([&]() { take("stop", "", 0, ""); });
	take_command->add_subcommand("status", "Show what the current or last take did")
	        ->callback([&]() { take("status", "", 0, ""); });

	auto take_device_command = app.add_subcommand("take-device", "Record the headset's own sources: passthrough cameras and raw microphone");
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
