// Copyright 2022, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Main file for WiVRn Monado service.
 */

#include "application.h"
#include "openxr/openxr.h"
#include "sleep_inhibitor.h"
#include "util/u_trace_marker.h"

#include "active_runtime.h"
#include "avahi_publisher.h"
#include "driver/configuration.h"
#include "driver/wivrn_connection.h"
#include "exit_codes.h"
#include "hypxr_recording_name.h"
#include "hypxr_sha256.h"
#include "ipc_server_cb.h"
#include "protocol_version.h"
#include "start_application.h"
#include "utils/overloaded.h"
#include "version.h"
#include "wivrn_config.h"
#include "wivrn_ipc.h"
#include "wivrn_packets.h"
#include "wivrn_sockets.h"

#include "wivrn_server_dbus.h"

#include <CLI/CLI.hpp>
#include <avahi-glib/glib-watch.h>
#include <chrono> // IWYU pragma: keep
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <libnotify/notification.h>
#include <magic_enum.hpp>
#include <memory>
#include <poll.h>
#include <random>
#include <sys/signalfd.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>

#include <gio/gio.h>
#include <glib-unix.h>
#include <glib.h>
#include <libnotify/notify.h>

#include <shared/ipc_protocol.h>
#include <util/u_file.h>

#if WIVRN_USE_SYSTEMD
#include "start_systemd_unit.h"
#endif

// Insert the on load constructor to init trace marker.
U_TRACE_TARGET_SETUP(U_TRACE_WHICH_SERVICE)

extern "C"
{
	int listen_socket = -1;
}

using namespace wivrn;
using namespace std::chrono_literals;

static std::unique_ptr<TCPListener> listener;
std::optional<wivrn::typed_socket<wivrn::UnixDatagram, from_monado::packets, to_monado::packets>> wivrn_ipc_socket_main_loop;
std::optional<wivrn::typed_socket<wivrn::UnixDatagram, to_monado::packets, from_monado::packets>> wivrn_ipc_socket_monado;

std::filesystem::path socket_path()
{
	char sock_file[PATH_MAX];
	size_t size = u_file_get_path_in_runtime_dir(XRT_IPC_MSG_SOCK_FILENAME, sock_file, PATH_MAX);

	return {sock_file, sock_file + size};
}

int create_listen_socket()
{
	sockaddr_un addr{};

	auto sock_file = socket_path();

	addr.sun_family = AF_UNIX;
	strcpy(addr.sun_path, sock_file.c_str());

	int fd = socket(PF_UNIX, SOCK_STREAM, 0);
	fcntl(fd, F_SETFD, FD_CLOEXEC);
	int ret = bind(fd, (struct sockaddr *)&addr, sizeof(addr));

	// no other instance is running, or we would have never arrived here
	if (ret < 0 && errno == EADDRINUSE)
	{
		std::cerr << "Removing stale socket file " << sock_file << std::endl;

		ret = unlink(sock_file.c_str());
		if (ret < 0)
		{
			std::cerr << "Failed to remove stale socket file " << sock_file << ": " << strerror(errno) << std::endl;
			throw std::system_error(errno, std::system_category());
		}
		ret = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
	}

	if (ret < 0)
	{
		std::cerr << "Could not bind socket to path " << sock_file << ": " << strerror(errno) << ". Is the service running already?" << std::endl;
		if (errno == EADDRINUSE)
		{
			std::cerr << "If WiVRn is not running, delete " << sock_file << " before starting a new instance" << std::endl;
		}
		close(fd);
		throw std::system_error(errno, std::system_category());
	}

	ret = listen(fd, IPC_MAX_CLIENTS);
	if (ret < 0)
	{
		close(fd);
		throw std::system_error(errno, std::system_category());
	}

	return fd;
}

static bool pressure_vessel_openxr_support()
{
	auto pv_var = std::getenv("PRESSURE_VESSEL_IMPORT_OPENXR_1_RUNTIMES");
	return pv_var and pv_var == std::string_view("1");
}

static void append_delim(std::string & to, std::string_view what, char delim)
{
	if (not to.empty())
		to += delim;
	to += what;
}

// search for the directory in path named needle
// with d = /a/b/c/d/e and needle = c
// return /a/b/c
// if it can't be found, return the full path
static std::filesystem::path find_dir(const std::filesystem::path & d, const std::filesystem::path & needle)
{
	for (auto copy = d; copy != copy.parent_path(); copy = copy.parent_path())
	{
		if (copy.filename() == needle)
			return copy;
	}
	return d;
}

static std::string steam_command()
{
	std::string command;

	if (not pressure_vessel_openxr_support())
		command = "PRESSURE_VESSEL_IMPORT_OPENXR_1_RUNTIMES=1";

	std::string_view home{"\0", 1};
	if (auto h = std::getenv("HOME"))
		home = h;

	if (auto p = active_runtime::openvr_compat_path().string(); not p.empty())
	{
		// /usr cannot be shared in pressure vessel container
		if (p.starts_with("/usr"))
			append_delim(command, " VR_OVERRIDE=/run/host" + p, ' ');
		else if (p.starts_with("/var") and not p.starts_with(home))
			append_delim(command, "PRESSURE_VESSEL_FILESYSTEMS_RW=" + find_dir(p, "io.github.wivrn.wivrn").string(), ' ');
	}

	if (not command.empty())
		command += " %command%";

	return command;
}

namespace
{
int control_pipe_fds[2];

GMainLoop * main_loop;
const AvahiPoll * poll_api;

guint server_watch;
guint server_kill_watch;
pid_t server_pid;
std::optional<std::jthread> connection_thread;

std::unique_ptr<children_manager> children;

bool quitting_main_loop;
bool do_fork;
bool do_active_runtime;
#if WIVRN_FEATURE_DEBUG_GUI
bool show_debug_gui;
#endif
wivrn::service_publication publication;

guint listener_watch;

wivrn_connection::encryption_state enc_state = wivrn_connection::encryption_state::enabled;
guint pairing_timeout;
std::string pin;
NotifyNotification * pin_notification;

// Delay until the next connection is allowed, increased after each incorrect attempt
const std::chrono::milliseconds default_delay_next_try = 10ms;
std::chrono::milliseconds delay_next_try = default_delay_next_try;

WivrnServer * dbus_server;

/* TODO: Document FSM
 */
std::optional<active_runtime> runtime_setter;
std::optional<avahi_publisher> publisher;
// logind inhibitors: "sleep" protects a live session from suspend, "idle" keeps the
// desktop from dimming/locking. They are separate objects so that their lifetimes can
// differ, see update_inhibitors().
std::optional<sleep_inhibitor> sleep_inhibitor_;
std::optional<sleep_inhibitor> idle_inhibitor_;
bool headset_is_connected = false;
// Last wear state received from the monado process, and whether one was received at all:
// a headset that has not reported yet is assumed to be worn.
bool headset_is_worn = true;
bool headset_wear_known = false;
bool recorder_control_supported = false;

struct pending_recorder_request
{
	GDBusMethodInvocation * invocation;
	guint timeout_source;
};

// A transfer legitimately takes minutes, so it is bounded by silence rather
// than by total duration: the driver reports progress and re-arms this.
struct pending_recorder_pull
{
	GDBusMethodInvocation * invocation;
	guint timeout_source;
	std::string name;
	std::filesystem::path temporary;
	std::filesystem::path destination;
};

std::unordered_map<uint64_t, pending_recorder_request> pending_recorder_requests;
std::unordered_map<uint64_t, pending_recorder_request> pending_recorder_lists;
std::unordered_map<uint64_t, pending_recorder_pull> pending_recorder_pulls;
// A take command answers as soon as the driver has run it -- there is no
// headset in the loop -- so it reuses the same correlated shape as the recorder
// commands without the recorder's long timeouts.
std::unordered_map<uint64_t, pending_recorder_request> pending_take_requests;
uint64_t next_recorder_request_id = 1;
constexpr size_t max_pending_recorder_requests = 16;
constexpr guint recorder_request_timeout_ms = 5000;
constexpr guint recorder_pull_stall_timeout_ms = 30000;
// Refreshed from the configuration when a headset connects
inhibit_policy inhibit = inhibit_policy::session;

void update_inhibitors();
void set_inhibitors_connected(bool connected);
void fail_pending_recorder_requests(const char * error_name, const char * message);
const char * recorder_error_name(wivrn::recorder_result result);
guint arm_recorder_pull_timeout(uint64_t request_id);
gboolean send_recorder_control(GDBusMethodInvocation * invocation,
                               wivrn::recorder_command_kind command_kind,
                               const wivrn::recorder_capture_request & capture,
                               const wivrn::recorder_device_take_request & take);

gboolean headset_connected(gint fd, GIOCondition condition, gpointer user_data);
void stop_listening();
void on_headset_info_packet(const wivrn::from_headset::headset_info_packet & info);
void expose_known_keys_on_dbus();
void set_encryption_state(wivrn_connection::encryption_state new_enc_state);

void start_publishing();
void stop_publishing();

void update_fsm();

void start_server(configuration config)
{
	server_pid = do_fork ? fork() : 0;

	if (server_pid < 0)
	{
		perror("fork");
		g_main_loop_quit(main_loop);
	}
	else if (server_pid == 0)
	{
		setenv("AMD_DEBUG", "lowlatencyenc", false);

		// https://github.com/WiVRn/WiVRn/issues/695
		// something is broken with Intel CCS under vaapi
		setenv("INTEL_DEBUG", "noccs", false);

		wivrn::ipc_server_cb server_cb;

		ipc_server_main_info server_info{
		        .udgci = {
		                .window_title = "WiVRn",
#if WIVRN_FEATURE_DEBUG_GUI
		                .open = (config.debug_gui or show_debug_gui) ? U_DEBUG_GUI_OPEN_ALWAYS : U_DEBUG_GUI_OPEN_AUTO,
#else
		                .open = U_DEBUG_GUI_OPEN_NEVER,
#endif
		        },
		        .no_stdin = true,
		};

		try
		{
			exit(ipc_server_main_common(&server_info, &server_cb, nullptr));
		}
		catch (std::exception & e)
		{
			std::cerr << e.what() << std::endl;
			exit(EXIT_FAILURE);
		}

		__builtin_unreachable();
	}
	else
	{
		std::cerr << "Server started, PID " << server_pid << std::endl;

		assert(server_watch == 0);
		assert(server_kill_watch == 0);
		wivrn_server_set_session_running(dbus_server, true);
		server_watch = g_child_watch_add(server_pid, [](pid_t, int status, void *) {
			wivrn_server_set_session_running(dbus_server, false);
			fail_pending_recorder_requests("io.github.wivrn.Server.RecorderDisconnected", "WiVRn driver exited while processing recorder command");
			recorder_control_supported = false;
			set_inhibitors_connected(false);
			wivrn_server_set_headset_connected(dbus_server, false);
			display_child_status(status, "Server");
			g_source_remove(server_watch);
			if (server_kill_watch)
				g_source_remove(server_kill_watch);

			server_watch = 0;
			server_kill_watch = 0;

			update_fsm(); }, nullptr);
	}

	if (do_active_runtime)
		runtime_setter.emplace();
}

void kill_server()
{
	wivrn_ipc_socket_main_loop->send(to_monado::stop{});

	// Send SIGTERM after 1s if it is still running
	server_kill_watch = g_timeout_add(1000, [](void *) {
		assert(server_pid > 0);
		kill(-server_pid, SIGTERM);
		return G_SOURCE_REMOVE; }, 0);
}

void start_listening()
{
	if (listener)
		return;

	assert(listener_watch == 0);

	listener = std::make_unique<TCPListener>(configuration().port);
	auto source_listener = g_unix_fd_source_new(listener->get_fd(), GIOCondition::G_IO_IN);
	g_source_set_callback(source_listener, G_SOURCE_FUNC(&headset_connected), nullptr, nullptr);
	listener_watch = g_source_attach(source_listener, nullptr);
	g_source_unref(source_listener);
}

void stop_listening()
{
	if (!listener)
		return;

	assert(listener_watch != 0);

	g_source_remove(listener_watch);
	listener_watch = 0;
	listener.reset();
}

void start_publishing()
{
	switch (publication)
	{
		case wivrn::service_publication::none:
			return;

		case wivrn::service_publication::avahi: {
			if (publisher)
				return;

			char protocol_string[17];
			sprintf(protocol_string, "%016" PRIx64, wivrn::protocol_version);
			std::map<std::string, std::string> TXT = {
			        {"protocol", protocol_string},
			        {"version", wivrn::display_version()},
			        {"cookie", server_cookie()},
			};
			auto configuration = wivrn::configuration();
			publisher.emplace(poll_api, configuration.hostname, "_wivrn._tcp", configuration.port, TXT);
		}
	}
}

void stop_publishing()
{
	publisher.reset();
}

void update_fsm()
{
	bool server_running = server_watch != 0 or connection_thread;
	bool app_running = children->running();

	if (quitting_main_loop)
	{
		connection_thread.reset();

		if (server_running)
			kill_server();

		if (app_running)
			children->stop();

		if (not server_running and not app_running)
		{
			children.reset(nullptr);
			g_main_loop_quit(main_loop);
		}
	}
	else
	{
		if (not server_running and app_running)
			children->stop();

		if (not server_running)
		{
			runtime_setter.reset();

			g_timeout_add(delay_next_try.count(), [](void *) {
				start_listening();
				start_publishing();
				wivrn_server_set_headset_connected(dbus_server, false);
				return G_SOURCE_REMOVE; }, 0);
		}
	}
}

int sigint(void * sig_nr)
{
	std::cerr << strsignal((uintptr_t)sig_nr) << std::endl;

	quitting_main_loop = true;

	update_fsm();

	return G_SOURCE_CONTINUE;
}

gboolean headset_connected_success(void *)
{
	assert(connection_thread);
	connection_thread.reset();

	if (enc_state == wivrn_connection::encryption_state::pairing)
		set_encryption_state(wivrn_connection::encryption_state::enabled);

	init_cleanup_functions();

	std::cerr << "Client connected" << std::endl;

	expose_known_keys_on_dbus();

	configuration c;
	start_server(c);
	try
	{
		children->start_application(c.application);
	}
	catch (std::exception & e)
	{
		std::cerr << "Failed to start application: " << e.what() << std::endl;
	}

	delay_next_try = default_delay_next_try;

	connection.reset();
	return G_SOURCE_REMOVE;
}

gboolean headset_connected_failed(void *)
{
	assert(connection_thread);
	connection_thread.reset();

	update_fsm();
	return G_SOURCE_REMOVE;
}

gboolean headset_connected_incorrect_pin(void *)
{
	assert(connection_thread);
	connection_thread.reset();

	delay_next_try = 2 * delay_next_try;
	std::cerr << "Waiting " << delay_next_try << " until the next attempt is allowed" << std::endl;

	update_fsm();
	return G_SOURCE_REMOVE;
}

gboolean headset_connected(gint fd, GIOCondition condition, gpointer user_data)
{
	// The listener and mDNS go live before on_name_acquired() has created
	// `children`. A headset whose connect attempt is already pending when the
	// main loop starts dispatches this source first and used to crash on the
	// null. Leave the connection in the backlog and let a later dispatch,
	// after the name is acquired, accept it.
	if (not children)
		return G_SOURCE_CONTINUE;

	assert(server_watch == 0);
	assert(not children->running());
	assert(not connection_thread);
	assert(listener);

	TCP tcp = listener->accept().first;
	stop_listening();
	stop_publishing();

	connection_thread.emplace([](std::stop_token stop_token, TCP && tcp, std::string pin, wivrn_connection::encryption_state enc_state) {
		try
		{
			connection = std::make_unique<wivrn_connection>(stop_token, enc_state, pin, std::move(tcp));
			g_main_context_invoke(nullptr, &headset_connected_success, nullptr);
		}
		catch (wivrn::incorrect_pin &)
		{
			std::cerr << "Incorrect PIN" << std::endl;
			g_main_context_invoke(nullptr, &headset_connected_incorrect_pin, nullptr);
		}
		catch (std::exception & e)
		{
			std::cerr << "Client connection failed: " << e.what() << std::endl;
			g_main_context_invoke(nullptr, &headset_connected_failed, nullptr);
		}
	},
	                          std::move(tcp),
	                          pin,
	                          enc_state);

	return G_SOURCE_CONTINUE;
}

// Whether the headset should be considered worn: a headset that has not reported its wear
// state yet is considered worn, so that "worn" is never worse than "session".
bool assume_worn()
{
	return headset_is_worn or not headset_wear_known;
}

const char * idle_inhibit_reason()
{
	if (not headset_is_connected)
		return "no headset connected";

	switch (inhibit)
	{
		case inhibit_policy::none:
			return "disabled by configuration";
		case inhibit_policy::sleep_only:
			return "only sleep is inhibited by configuration";
		case inhibit_policy::session:
			return "a headset is connected";
		case inhibit_policy::worn:
			if (not headset_wear_known)
				return "headset has not reported whether it is worn";
			return headset_is_worn ? "headset is worn" : "headset is not worn";
	}

	return "unknown";
}

void update_inhibitors()
{
	const bool want_sleep = headset_is_connected and inhibit != inhibit_policy::none;

	const bool want_idle = headset_is_connected and
	                       (inhibit == inhibit_policy::session or
	                        (inhibit == inhibit_policy::worn and assume_worn()));

	if (want_sleep and not sleep_inhibitor_)
		sleep_inhibitor_.emplace("sleep");
	else if (not want_sleep and sleep_inhibitor_)
		sleep_inhibitor_.reset();

	if (want_idle and not idle_inhibitor_)
	{
		std::cerr << "Inhibiting idle: " << idle_inhibit_reason() << std::endl;
		idle_inhibitor_.emplace("idle");
	}
	else if (not want_idle and idle_inhibitor_)
	{
		std::cerr << "Releasing idle inhibitor: " << idle_inhibit_reason() << std::endl;
		idle_inhibitor_.reset();
	}
}

void set_inhibitors_connected(bool connected)
{
	if (connected and not headset_is_connected)
	{
		// New connection: assume the headset is worn until it tells us otherwise
		headset_is_worn = true;
		headset_wear_known = false;
		inhibit = configuration().inhibit;
	}

	headset_is_connected = connected;
	update_inhibitors();
}

void set_headset_worn(bool worn)
{
	headset_wear_known = true;
	headset_is_worn = worn;
	update_inhibitors();
}

gboolean control_received(gint fd, GIOCondition condition, gpointer user_data)
{
	auto packet = wivrn_ipc_socket_main_loop->receive();
	if (packet)
	{
		std::visit(utils::overloaded{
		                   [&](const wivrn::from_headset::headset_info_packet & info) {
			                   on_headset_info_packet(info);
			                   set_inhibitors_connected(true);
			                   wivrn_server_set_headset_connected(dbus_server, true);
		                   },
		                   [&](const wivrn::from_headset::settings_changed & settings) {
			                   wivrn_server_set_preferred_refresh_rate(dbus_server, settings.preferred_refresh_rate);
			                   wivrn_server_set_bitrate(dbus_server, settings.bitrate_bps);
		                   },
		                   [&](const wivrn::from_headset::start_app & request) {
			                   const auto & apps = list_applications();
			                   if (auto it = apps.find(request.app_id); it != apps.end())
			                   {
				                   try
				                   {
					                   children->start_application(it->second.exec, it->second.path);
				                   }
				                   catch (std::exception & e)
				                   {
					                   std::cerr << "Failed to launch application " << it->second.name.at("") << ": " << e.what() << std::endl;
				                   }
			                   }
		                   },
		                   [&](const from_monado::headset_connected &) {
			                   stop_publishing();
			                   set_inhibitors_connected(true);
			                   wivrn_server_set_headset_connected(dbus_server, true);
		                   },
		                   [&](const from_monado::headset_disconnected &) {
			                   fail_pending_recorder_requests("io.github.wivrn.Server.RecorderDisconnected", "headset disconnected while processing recorder command");
			                   recorder_control_supported = false;
			                   start_publishing();
			                   set_inhibitors_connected(false);
			                   wivrn_server_set_headset_connected(dbus_server, false);
			                   wivrn_server_set_client_tab(dbus_server, "");
			                   wivrn_server_set_battery(dbus_server, g_variant_new("(bbd)", FALSE, FALSE, 0.0));
		                   },
		                   [&](const wivrn::from_headset::stream_tab_changed & event) {
			                   wivrn_server_set_client_tab(dbus_server, magic_enum::enum_name(event.tab).data());
		                   },
		                   [&](const wivrn::from_headset::battery & b) {
			                   wivrn_server_set_battery(dbus_server,
			                                            g_variant_new("(bbd)", b.present, b.charging, (double)b.charge));
		                   },
		                   [&](const from_monado::headset_wear & w) {
			                   set_headset_worn(w.worn);
		                   },
		                   [&](const from_monado::server_error & e) {
			                   wivrn_server_emit_server_error(dbus_server, e.where.c_str(), e.message.c_str());
		                   },
		                   [&](const wivrn::from_headset::recorder_status & status) {
			                   auto it = pending_recorder_requests.find(status.request_id);
			                   if (it == pending_recorder_requests.end())
			                   {
				                   std::cerr << "Ignoring recorder response for unknown request " << status.request_id << std::endl;
				                   return;
			                   }

			                   auto invocation = it->second.invocation;
			                   g_source_remove(it->second.timeout_source);
			                   pending_recorder_requests.erase(it);

			                   if (status.result != recorder_result::ok)
			                   {
				                   const char * error_name = "io.github.wivrn.Server.RecorderInternalError";
				                   if (status.result == recorder_result::unsupported)
					                   error_name = "io.github.wivrn.Server.RecorderUnsupported";
				                   else if (status.result == recorder_result::rejected)
					                   error_name = "io.github.wivrn.Server.RecorderRejected";

				                   auto detail = status.detail;
				                   if (status.output)
					                   detail += "; output=" + *status.output;
				                   g_dbus_method_invocation_return_dbus_error(invocation, error_name, detail.c_str());
			                   }
			                   else
			                   {
				                   const auto state = magic_enum::enum_name(status.state);
				                   const auto output = status.output.value_or("");
				                   g_dbus_method_invocation_return_value(
				                           invocation,
				                           g_variant_new("(sss)", std::string(state).c_str(), status.detail.c_str(), output.c_str()));
			                   }
			                   g_object_unref(invocation);
		                   },
		                   [&](const wivrn::from_headset::recorder_listing & listing) {
			                   auto it = pending_recorder_lists.find(listing.request_id);
			                   if (it == pending_recorder_lists.end())
			                   {
				                   std::cerr << "Ignoring recorder listing for unknown request " << listing.request_id << std::endl;
				                   return;
			                   }

			                   auto invocation = it->second.invocation;
			                   g_source_remove(it->second.timeout_source);
			                   pending_recorder_lists.erase(it);

			                   if (listing.result != recorder_result::ok)
			                   {
				                   g_dbus_method_invocation_return_dbus_error(invocation, recorder_error_name(listing.result), listing.detail.c_str());
			                   }
			                   else
			                   {
				                   GVariantBuilder builder;
				                   g_variant_builder_init(&builder, G_VARIANT_TYPE("a(stxb)"));
				                   for (const auto & entry: listing.entries)
					                   g_variant_builder_add(&builder, "(stxb)", entry.name.c_str(), guint64(entry.size), gint64(entry.modified_s), gboolean(entry.complete));

				                   g_dbus_method_invocation_return_value(invocation, g_variant_new("(a(stxb))", &builder));
			                   }
			                   g_object_unref(invocation);
		                   },
		                   [&](const from_monado::take_status & status) {
			                   auto it = pending_take_requests.find(status.request_id);
			                   if (it == pending_take_requests.end())
			                   {
				                   std::cerr << "Ignoring take response for unknown request " << status.request_id << std::endl;
				                   return;
			                   }

			                   auto invocation = it->second.invocation;
			                   g_source_remove(it->second.timeout_source);
			                   pending_take_requests.erase(it);

			                   if (status.state == wivrn::take_state::failed)
			                   {
				                   g_dbus_method_invocation_return_dbus_error(
				                           invocation,
				                           "io.github.wivrn.Server.TakeFailed",
				                           status.detail.empty() ? "the take failed" : status.detail.c_str());
			                   }
			                   else
			                   {
				                   const auto state = magic_enum::enum_name(status.state);
				                   g_dbus_method_invocation_return_value(
				                           invocation,
				                           g_variant_new("(ssstt)",
				                                         std::string(state).c_str(),
				                                         status.detail.c_str(),
				                                         status.bundle_path.c_str(),
				                                         guint64(status.frames),
				                                         guint64(status.frames_dropped)));
			                   }
			                   g_object_unref(invocation);
		                   },
		                   [&](const from_monado::recorder_pull_progress & progress) {
			                   // Every report of progress buys the transfer another stall timeout
			                   auto it = pending_recorder_pulls.find(progress.request_id);
			                   if (it == pending_recorder_pulls.end())
				                   return;

			                   g_source_remove(it->second.timeout_source);
			                   it->second.timeout_source = arm_recorder_pull_timeout(progress.request_id);
		                   },
		                   [&](const from_monado::recorder_pull_result & result) {
			                   auto it = pending_recorder_pulls.find(result.request_id);
			                   if (it == pending_recorder_pulls.end())
			                   {
				                   std::cerr << "Ignoring recorder transfer result for unknown request " << result.request_id << std::endl;
				                   return;
			                   }

			                   auto pending = std::move(it->second);
			                   g_source_remove(pending.timeout_source);
			                   pending_recorder_pulls.erase(it);

			                   auto fail = [&](const char * error_name, const std::string & message) {
				                   g_dbus_method_invocation_return_dbus_error(pending.invocation, error_name, message.c_str());
				                   g_object_unref(pending.invocation);
			                   };

			                   // The partial download survives every failure below except a checksum
			                   // mismatch, so an interrupted pull resumes instead of starting over.
			                   if (result.result != recorder_result::ok)
			                   {
				                   // Unless it can no longer belong to this recording: a partial
				                   // longer than the file on the headset would refuse every resume
				                   // from here on, so drop it and let the next pull start clean.
				                   std::error_code stale_error;
				                   const auto partial = std::filesystem::file_size(pending.temporary, stale_error);
				                   if (not stale_error and result.headset_size and partial > result.headset_size)
				                   {
					                   std::filesystem::remove(pending.temporary, stale_error);
					                   return fail(recorder_error_name(result.result),
					                               result.detail + "; the partial download did not match the recording and was discarded");
				                   }

				                   return fail(recorder_error_name(result.result), result.detail);
			                   }

			                   if (not result.digest_valid)
				                   return fail("io.github.wivrn.Server.RecorderChecksumMismatch", "the headset did not report a checksum");

			                   std::error_code error;
			                   const auto written = std::filesystem::file_size(pending.temporary, error);
			                   if (error)
				                   return fail("io.github.wivrn.Server.RecorderInternalError", "cannot read " + pending.temporary.string() + ": " + error.message());

			                   if (written != result.size)
				                   return fail("io.github.wivrn.Server.RecorderChecksumMismatch",
				                               "downloaded " + std::to_string(written) + " bytes, the headset sent " + std::to_string(result.size));

			                   wivrn::sha256_digest digest;
			                   try
			                   {
				                   digest = sha256_of_file(pending.temporary.string());
			                   }
			                   catch (const std::exception & e)
			                   {
				                   return fail("io.github.wivrn.Server.RecorderInternalError", e.what());
			                   }

			                   if (digest != result.sha256)
			                   {
				                   // Refusing to keep bytes we cannot vouch for: the next pull starts over
				                   std::filesystem::remove(pending.temporary, error);
				                   return fail("io.github.wivrn.Server.RecorderChecksumMismatch",
				                               "checksum mismatch for " + pending.name + ", the partial download was discarded");
			                   }

			                   std::filesystem::rename(pending.temporary, pending.destination, error);
			                   if (error)
				                   return fail("io.github.wivrn.Server.RecorderInternalError",
				                               "cannot rename " + pending.temporary.string() + ": " + error.message());

			                   g_dbus_method_invocation_return_value(
			                           pending.invocation,
			                           g_variant_new("(sts)", pending.destination.c_str(), guint64(written), wivrn::to_hex(digest).c_str()));
			                   g_object_unref(pending.invocation);
		                   },
		           },
		           *packet);
	}

	return G_SOURCE_CONTINUE;
}

void set_encryption_state(wivrn_connection::encryption_state new_enc_state)
{
	// TODO translate the notifications
	if (pin_notification)
	{
		notify_notification_close(pin_notification, nullptr);
		g_object_unref(G_OBJECT(pin_notification));
		pin_notification = nullptr;
	}

	switch (new_enc_state)
	{
		case wivrn_connection::encryption_state::disabled:
			pin = "";
			std::cerr << "Encryption is disabled" << std::endl;
			wivrn_server_set_pairing_enabled(dbus_server, false);
			wivrn_server_set_encryption_enabled(dbus_server, false);
			break;

		case wivrn_connection::encryption_state::enabled:
			pin = "";
			if (enc_state != wivrn_connection::encryption_state::enabled)
				std::cerr << "Headset pairing is disabled" << std::endl;

			wivrn_server_set_pairing_enabled(dbus_server, false);
			wivrn_server_set_encryption_enabled(dbus_server, true);
			break;

		case wivrn_connection::encryption_state::pairing:
			std::random_device rd;
			std::mt19937 gen(rd());
			std::uniform_int_distribution<> distrib(0, 999999);

			char buffer[7];
			snprintf(buffer, 7, "%06d", distrib(gen));
			pin = buffer;
			std::cerr << "To pair a new headset use PIN code: " << pin << std::endl;
			wivrn_server_set_pairing_enabled(dbus_server, true);
			wivrn_server_set_encryption_enabled(dbus_server, true);

			// Desktop notification
			pin_notification = notify_notification_new("PIN", pin.c_str(), "dialog-password");
			notify_notification_set_timeout(pin_notification, NOTIFY_EXPIRES_NEVER);
			// TODO: notify_notification_set_image_from_pixbuf
			notify_notification_show(pin_notification, nullptr);

			break;
	}

	enc_state = new_enc_state;
	wivrn_server_set_pin(dbus_server, pin.c_str());
}

gboolean on_handle_disconnect(WivrnServer * skeleton,
                              GDBusMethodInvocation * invocation,
                              gpointer user_data)
{
	wivrn_ipc_socket_main_loop->send(to_monado::disconnect{});

	g_dbus_method_invocation_return_value(invocation, nullptr);
	return G_SOURCE_CONTINUE;
}

gboolean on_handle_quit(WivrnServer * skeleton, GDBusMethodInvocation * invocation, gpointer user_data)
{
	fail_pending_recorder_requests("io.github.wivrn.Server.RecorderUnavailable", "WiVRn server is shutting down");
	quitting_main_loop = true;
	update_fsm();

	g_dbus_method_invocation_return_value(invocation, nullptr);
	return G_SOURCE_CONTINUE;
}

void fail_pending_recorder_requests(const char * error_name, const char * message)
{
	for (auto * requests: {&pending_recorder_requests, &pending_recorder_lists})
	{
		for (auto & [request_id, pending]: *requests)
		{
			g_source_remove(pending.timeout_source);
			g_dbus_method_invocation_return_dbus_error(pending.invocation, error_name, message);
			g_object_unref(pending.invocation);
		}
		requests->clear();
	}

	// The partially downloaded file is deliberately kept: the next pull resumes
	// from where this one stopped. Only the final name is ever completed, and
	// only after the checksum matches.
	for (auto & [request_id, pending]: pending_recorder_pulls)
	{
		g_source_remove(pending.timeout_source);
		g_dbus_method_invocation_return_dbus_error(pending.invocation, error_name, message);
		g_object_unref(pending.invocation);
	}
	pending_recorder_pulls.clear();

	// A take that was running when the driver died has already lost the
	// process that would have finished its bundle. Say so to whoever asked
	// rather than leave the call hanging.
	for (auto & [request_id, pending]: pending_take_requests)
	{
		g_source_remove(pending.timeout_source);
		g_dbus_method_invocation_return_dbus_error(pending.invocation, error_name, message);
		g_object_unref(pending.invocation);
	}
	pending_take_requests.clear();
}

// Completes the invocation with an error and returns false when the recorder
// cannot be reached at all.
bool recorder_reachable(GDBusMethodInvocation * invocation)
{
	if (enc_state == wivrn_connection::encryption_state::disabled)
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.RecorderEncryptionRequired", "recorder control requires an encrypted headset connection");
		return false;
	}

	if (not headset_is_connected)
	{
		g_dbus_method_invocation_return_dbus_error(invocation, "io.github.wivrn.Server.RecorderUnavailable", "no headset is connected");
		return false;
	}

	if (not recorder_control_supported)
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.RecorderUnsupported", "connected headset does not support recorder control");
		return false;
	}

	return true;
}

uint64_t allocate_recorder_request_id()
{
	uint64_t request_id;
	do
	{
		request_id = next_recorder_request_id++;
	} while (request_id == 0 or
	         pending_recorder_requests.contains(request_id) or
	         pending_recorder_lists.contains(request_id) or
	         pending_recorder_pulls.contains(request_id) or
	         pending_take_requests.contains(request_id));

	return request_id;
}

const char * recorder_error_name(recorder_result result)
{
	switch (result)
	{
		case recorder_result::unsupported:
			return "io.github.wivrn.Server.RecorderUnsupported";
		case recorder_result::rejected:
			return "io.github.wivrn.Server.RecorderRejected";
		default:
			return "io.github.wivrn.Server.RecorderInternalError";
	}
}

gboolean on_handle_recorder_command(WivrnServer * skeleton, GDBusMethodInvocation * invocation, const gchar * command, guint max_width_px, guint fps, guint bitrate_bps, gpointer user_data)
{
	if (not recorder_reachable(invocation))
		return G_SOURCE_CONTINUE;

	if (pending_recorder_requests.size() >= max_pending_recorder_requests)
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.RecorderBusy", "too many recorder commands are awaiting responses");
		return G_SOURCE_CONTINUE;
	}

	auto command_kind = magic_enum::enum_cast<recorder_command_kind>(command);
	// The take commands share the enum but not this method: they carry their
	// own settings and are reached through RecorderDeviceTake.
	if (not command_kind or *command_kind > recorder_command_kind::status)
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.InvalidRecorderCommand", "recorder command must be start, stop, or status");
		return G_SOURCE_CONTINUE;
	}

	// Capture settings are chosen for one recording, when it starts. Silently
	// dropping them on a stop or a status would let a caller believe a running
	// capture had been retuned.
	const recorder_capture_request capture{
	        .max_width_px = max_width_px,
	        .fps = fps,
	        .bitrate_bps = bitrate_bps,
	};
	if (*command_kind != recorder_command_kind::start and (capture.max_width_px or capture.fps or capture.bitrate_bps))
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.InvalidRecorderCommand", "capture settings can only be given to a start command");
		return G_SOURCE_CONTINUE;
	}

	return send_recorder_control(invocation, *command_kind, capture, {});
}

// Dispatches one recorder_control packet and hangs the invocation on the same
// pending-request table the plain recorder commands use: a device take answers
// with the same recorder_status packet, so everything downstream of here --
// timeout, disconnect handling, error mapping -- is already written.
gboolean send_recorder_control(GDBusMethodInvocation * invocation,
                               recorder_command_kind command_kind,
                               const recorder_capture_request & capture,
                               const recorder_device_take_request & take)
{
	const uint64_t request_id = allocate_recorder_request_id();
	auto timeout_source = g_timeout_add_full(
	        G_PRIORITY_DEFAULT,
	        recorder_request_timeout_ms,
	        [](gpointer data) {
		        const auto request_id = *static_cast<uint64_t *>(data);
		        auto it = pending_recorder_requests.find(request_id);
		        if (it == pending_recorder_requests.end())
			        return G_SOURCE_REMOVE;

		        auto invocation = it->second.invocation;
		        pending_recorder_requests.erase(it);
		        g_dbus_method_invocation_return_dbus_error(
		                invocation, "io.github.wivrn.Server.RecorderTimeout", "headset did not answer recorder command in time");
		        g_object_unref(invocation);
		        return G_SOURCE_REMOVE;
	        },
	        new uint64_t(request_id),
	        [](gpointer data) { delete static_cast<uint64_t *>(data); });

	pending_recorder_requests.emplace(
	        request_id,
	        pending_recorder_request{
	                .invocation = G_DBUS_METHOD_INVOCATION(g_object_ref(invocation)),
	                .timeout_source = timeout_source,
	        });
	try
	{
		wivrn_ipc_socket_main_loop->send(to_headset::recorder_control{
		        .request_id = request_id,
		        .command = command_kind,
		        .capture = capture,
		        .take = take,
		});
	}
	catch (const std::exception & e)
	{
		auto it = pending_recorder_requests.find(request_id);
		g_source_remove(it->second.timeout_source);
		pending_recorder_requests.erase(it);
		g_dbus_method_invocation_return_dbus_error(invocation, "io.github.wivrn.Server.RecorderUnavailable", e.what());
		g_object_unref(invocation);
	}
	return G_SOURCE_CONTINUE;
}

gboolean on_handle_recorder_device_take(WivrnServer * skeleton,
                                        GDBusMethodInvocation * invocation,
                                        const gchar * command,
                                        gboolean cameras,
                                        gboolean mic,
                                        guint camera_width,
                                        guint camera_height,
                                        gpointer user_data)
{
	if (not recorder_reachable(invocation))
		return G_SOURCE_CONTINUE;

	if (pending_recorder_requests.size() >= max_pending_recorder_requests)
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.RecorderBusy", "too many recorder commands are awaiting responses");
		return G_SOURCE_CONTINUE;
	}

	const std::string_view verb = command ? command : "";
	recorder_command_kind command_kind;
	if (verb == "start")
		command_kind = recorder_command_kind::take_start;
	else if (verb == "stop")
		command_kind = recorder_command_kind::take_stop;
	else if (verb == "status")
		command_kind = recorder_command_kind::take_status;
	else
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.InvalidRecorderCommand", "take command must be start, stop, or status");
		return G_SOURCE_CONTINUE;
	}

	const recorder_device_take_request take{
	        .cameras = bool(cameras),
	        .mic = bool(mic),
	        .camera_width_px = camera_width,
	        .camera_height_px = camera_height,
	};

	if (command_kind != recorder_command_kind::take_start and
	    (take.cameras or take.mic or take.camera_width_px or take.camera_height_px))
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.InvalidRecorderCommand", "take settings can only be given to a start command");
		return G_SOURCE_CONTINUE;
	}

	// A take that records nothing is a mistake worth naming rather than an
	// empty success: it would produce a bundle with no sources in it.
	if (command_kind == recorder_command_kind::take_start and not take.cameras and not take.mic)
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.InvalidRecorderCommand", "a take must record at least one of the cameras and the microphone");
		return G_SOURCE_CONTINUE;
	}

	// A size is a pair. Half of one would silently become "the default" on the
	// other axis, which is not what anybody asking for 1280x960 means.
	if (bool(take.camera_width_px) != bool(take.camera_height_px))
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.InvalidRecorderCommand", "a camera size needs both a width and a height");
		return G_SOURCE_CONTINUE;
	}

	return send_recorder_control(invocation, command_kind, {}, take);
}

gboolean on_handle_recorder_list(WivrnServer * skeleton, GDBusMethodInvocation * invocation, gpointer user_data)
{
	if (not recorder_reachable(invocation))
		return G_SOURCE_CONTINUE;

	if (pending_recorder_lists.size() >= max_pending_recorder_requests)
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.RecorderBusy", "too many recorder commands are awaiting responses");
		return G_SOURCE_CONTINUE;
	}

	const uint64_t request_id = allocate_recorder_request_id();
	auto timeout_source = g_timeout_add_full(
	        G_PRIORITY_DEFAULT,
	        recorder_request_timeout_ms,
	        [](gpointer data) {
		        const auto request_id = *static_cast<uint64_t *>(data);
		        auto it = pending_recorder_lists.find(request_id);
		        if (it == pending_recorder_lists.end())
			        return G_SOURCE_REMOVE;

		        auto invocation = it->second.invocation;
		        pending_recorder_lists.erase(it);
		        g_dbus_method_invocation_return_dbus_error(
		                invocation, "io.github.wivrn.Server.RecorderTimeout", "headset did not answer recorder command in time");
		        g_object_unref(invocation);
		        return G_SOURCE_REMOVE;
	        },
	        new uint64_t(request_id),
	        [](gpointer data) { delete static_cast<uint64_t *>(data); });

	pending_recorder_lists.emplace(
	        request_id,
	        pending_recorder_request{
	                .invocation = G_DBUS_METHOD_INVOCATION(g_object_ref(invocation)),
	                .timeout_source = timeout_source,
	        });
	try
	{
		wivrn_ipc_socket_main_loop->send(to_headset::recorder_list{.request_id = request_id});
	}
	catch (const std::exception & e)
	{
		auto it = pending_recorder_lists.find(request_id);
		g_source_remove(it->second.timeout_source);
		pending_recorder_lists.erase(it);
		g_dbus_method_invocation_return_dbus_error(invocation, "io.github.wivrn.Server.RecorderUnavailable", e.what());
		g_object_unref(invocation);
	}
	return G_SOURCE_CONTINUE;
}

// A transfer only fails on silence, not on duration; every progress report from
// the driver re-arms this.
guint arm_recorder_pull_timeout(uint64_t request_id)
{
	return g_timeout_add_full(
	        G_PRIORITY_DEFAULT,
	        recorder_pull_stall_timeout_ms,
	        [](gpointer data) {
		        const auto request_id = *static_cast<uint64_t *>(data);
		        auto it = pending_recorder_pulls.find(request_id);
		        if (it == pending_recorder_pulls.end())
			        return G_SOURCE_REMOVE;

		        auto invocation = it->second.invocation;
		        pending_recorder_pulls.erase(it);
		        g_dbus_method_invocation_return_dbus_error(
		                invocation, "io.github.wivrn.Server.RecorderTimeout", "the transfer stalled; the partial download was kept and the next pull resumes it");
		        g_object_unref(invocation);

		        // Stop the headset from trickling into a download nobody is waiting for
		        try
		        {
			        wivrn_ipc_socket_main_loop->send(to_monado::recorder_pull_cancel{.request_id = request_id});
		        }
		        catch (const std::exception & e)
		        {
			        std::cerr << "Cannot cancel stalled recorder transfer: " << e.what() << std::endl;
		        }
		        return G_SOURCE_REMOVE;
	        },
	        new uint64_t(request_id),
	        [](gpointer data) { delete static_cast<uint64_t *>(data); });
}

gboolean on_handle_take_command(WivrnServer * skeleton,
                                GDBusMethodInvocation * invocation,
                                const gchar * command,
                                const gchar * output_directory,
                                guint overlay_hz,
                                const gchar * encoder,
                                gpointer user_data)
{
	auto command_kind = magic_enum::enum_cast<wivrn::take_command_kind>(command);
	if (not command_kind)
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.InvalidTakeCommand", "take command must be start, stop, or status");
		return G_SOURCE_CONTINUE;
	}

	// A take records the compositor's eye buffers and the application audio,
	// both of which only exist while a headset is streaming. Stopping one, or
	// asking what it did, deliberately does not need a headset: that is the
	// case where a session died mid-take and the bundle still has to be
	// finished and reported.
	if (*command_kind == wivrn::take_command_kind::start and not headset_is_connected)
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.TakeUnavailable", "no headset is connected, so there is nothing to record");
		return G_SOURCE_CONTINUE;
	}

	if (not wivrn_ipc_socket_main_loop)
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.TakeUnavailable", "the WiVRn session process is not running");
		return G_SOURCE_CONTINUE;
	}

	if (pending_take_requests.size() >= max_pending_recorder_requests)
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.TakeBusy", "too many take commands are awaiting responses");
		return G_SOURCE_CONTINUE;
	}

	// Path policy belongs here, not in the driver: the same rule the recorder
	// pull uses, so takes and pulls land in the same place by default.
	std::filesystem::path directory = output_directory and *output_directory
	                                          ? std::filesystem::path(output_directory)
	                                          : std::filesystem::path(g_get_home_dir()) / "Videos";
	if (not directory.is_absolute())
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.InvalidTakeOutput", "output directory must be an absolute path");
		return G_SOURCE_CONTINUE;
	}

	if (*command_kind == wivrn::take_command_kind::start)
	{
		std::error_code error;
		std::filesystem::create_directories(directory, error);
		if (not std::filesystem::is_directory(directory))
		{
			g_dbus_method_invocation_return_dbus_error(
			        invocation,
			        "io.github.wivrn.Server.InvalidTakeOutput",
			        ("cannot create " + directory.string() + ": " + error.message()).c_str());
			return G_SOURCE_CONTINUE;
		}
	}

	char protocol_string[19];
	sprintf(protocol_string, "0x%016" PRIx64, wivrn::protocol_version);

	const uint64_t request_id = allocate_recorder_request_id();
	auto timeout_source = g_timeout_add_full(
	        G_PRIORITY_DEFAULT,
	        recorder_request_timeout_ms,
	        [](gpointer data) {
		        const auto request_id = *static_cast<uint64_t *>(data);
		        auto it = pending_take_requests.find(request_id);
		        if (it == pending_take_requests.end())
			        return G_SOURCE_REMOVE;

		        auto invocation = it->second.invocation;
		        pending_take_requests.erase(it);
		        g_dbus_method_invocation_return_dbus_error(
		                invocation, "io.github.wivrn.Server.TakeTimeout", "the session process did not answer the take command in time");
		        g_object_unref(invocation);
		        return G_SOURCE_REMOVE;
	        },
	        new uint64_t(request_id),
	        [](gpointer data) { delete static_cast<uint64_t *>(data); });

	pending_take_requests.emplace(
	        request_id,
	        pending_recorder_request{
	                .invocation = G_DBUS_METHOD_INVOCATION(g_object_ref(invocation)),
	                .timeout_source = timeout_source,
	        });

	try
	{
		wivrn_ipc_socket_main_loop->send(to_monado::take_control{
		        .request_id = request_id,
		        .command = *command_kind,
		        .output_directory = directory.string(),
		        .overlay_hz = overlay_hz,
		        .encoder = encoder ? encoder : "",
		        .git_desc = wivrn::git_version,
		        .tree_commit = wivrn::git_commit,
		        .protocol_version_hex = protocol_string,
		});
	}
	catch (const std::exception & e)
	{
		auto it = pending_take_requests.find(request_id);
		g_source_remove(it->second.timeout_source);
		pending_take_requests.erase(it);
		g_dbus_method_invocation_return_dbus_error(invocation, "io.github.wivrn.Server.TakeUnavailable", e.what());
		g_object_unref(invocation);
	}
	return G_SOURCE_CONTINUE;
}

gboolean on_handle_recorder_pull(WivrnServer * skeleton,
                                 GDBusMethodInvocation * invocation,
                                 const gchar * name,
                                 const gchar * output_directory,
                                 gboolean while_streaming,
                                 gpointer user_data)
{
	if (not recorder_reachable(invocation))
		return G_SOURCE_CONTINUE;

	// The host only ever names a recording. Everything else -- paths, dot
	// segments, in-progress captures -- is refused before the request is sent.
	if (not wivrn::is_valid_recording_name(name))
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.InvalidRecorderName", "not a recording name");
		return G_SOURCE_CONTINUE;
	}

	if (not pending_recorder_pulls.empty())
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.RecorderBusy", "another recording is already being transferred");
		return G_SOURCE_CONTINUE;
	}

	std::filesystem::path directory = output_directory and *output_directory
	                                          ? std::filesystem::path(output_directory)
	                                          : std::filesystem::path(g_get_home_dir()) / "Videos";
	if (not directory.is_absolute())
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.InvalidRecorderOutput", "output directory must be an absolute path");
		return G_SOURCE_CONTINUE;
	}

	// A take's camera video is named "cameras/<file>", so the destination can be
	// one level below the directory the caller named. The temporary is derived
	// from the destination rather than from the name, or the dot that hides it
	// would land on the subdirectory instead of on the file.
	const std::filesystem::path destination = directory / std::string(name);
	const std::filesystem::path destination_directory = destination.parent_path();
	const std::filesystem::path temporary = destination_directory / ("." + destination.filename().string() + ".part");

	std::error_code error;
	std::filesystem::create_directories(destination_directory, error);
	if (not std::filesystem::is_directory(destination_directory))
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation,
		        "io.github.wivrn.Server.InvalidRecorderOutput",
		        ("cannot create " + destination_directory.string() + ": " + error.message()).c_str());
		return G_SOURCE_CONTINUE;
	}

	if (std::filesystem::exists(destination))
	{
		g_dbus_method_invocation_return_dbus_error(
		        invocation, "io.github.wivrn.Server.RecorderExists", (destination.string() + " already exists").c_str());
		return G_SOURCE_CONTINUE;
	}

	// An interrupted download is resumed rather than restarted; the headset
	// hashes the whole file anyway, so a stale partial can only fail the
	// checksum, never produce a bad recording.
	uint64_t offset = 0;
	if (std::filesystem::is_regular_file(temporary))
	{
		error.clear();
		const auto size = std::filesystem::file_size(temporary, error);
		if (not error)
			offset = size;
	}

	const uint64_t request_id = allocate_recorder_request_id();
	pending_recorder_pulls.emplace(
	        request_id,
	        pending_recorder_pull{
	                .invocation = G_DBUS_METHOD_INVOCATION(g_object_ref(invocation)),
	                .timeout_source = arm_recorder_pull_timeout(request_id),
	                .name = name,
	                .temporary = temporary,
	                .destination = destination,
	        });

	try
	{
		wivrn_ipc_socket_main_loop->send(to_monado::recorder_pull{
		        .request_id = request_id,
		        .name = name,
		        .destination = temporary.string(),
		        .offset = offset,
		        .while_streaming = bool(while_streaming),
		});
	}
	catch (const std::exception & e)
	{
		auto it = pending_recorder_pulls.find(request_id);
		g_source_remove(it->second.timeout_source);
		pending_recorder_pulls.erase(it);
		g_dbus_method_invocation_return_dbus_error(invocation, "io.github.wivrn.Server.RecorderUnavailable", e.what());
		g_object_unref(invocation);
	}
	return G_SOURCE_CONTINUE;
}

gboolean on_handle_revoke_key(WivrnServer * skeleton, GDBusMethodInvocation * invocation, gpointer user_data)
{
	GVariant * args = g_dbus_method_invocation_get_parameters(invocation);

	char * publickey;
	g_variant_get_child(args, 0, "s", &publickey);

	wivrn::remove_known_key(publickey);

	g_free(publickey);

	expose_known_keys_on_dbus();
	g_dbus_method_invocation_return_value(invocation, nullptr);
	return G_SOURCE_CONTINUE;
}

gboolean on_handle_rename_key(WivrnServer * skeleton, GDBusMethodInvocation * invocation, gpointer user_data)
{
	GVariant * args = g_dbus_method_invocation_get_parameters(invocation);

	char * publickey;
	char * name;
	g_variant_get_child(args, 0, "s", &publickey);
	g_variant_get_child(args, 1, "s", &name);

	wivrn::rename_known_key({.public_key = publickey, .name = name});

	g_free(publickey);
	g_free(name);

	expose_known_keys_on_dbus();
	g_dbus_method_invocation_return_value(invocation, nullptr);
	return G_SOURCE_CONTINUE;
}

gboolean on_handle_enable_pairing(WivrnServer * skeleton, GDBusMethodInvocation * invocation, gpointer user_data)
{
	bool server_running = server_watch != 0 or connection_thread;
	if (server_running)
	{
		std::cerr << "Cannot enable pairing while session is active." << pin << std::endl;
		g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", ""));

		return G_SOURCE_CONTINUE;
	}

	set_encryption_state(wivrn_connection::encryption_state::pairing);

	if (pairing_timeout)
		g_source_remove(pairing_timeout);

	int timeout_secs;
	GVariant * args = g_dbus_method_invocation_get_parameters(invocation);
	g_variant_get_child(args, 0, "i", &timeout_secs);

	if (timeout_secs > 0)
	{
		pairing_timeout = g_timeout_add(timeout_secs * 1000, [](void *) {
			pairing_timeout = 0;
			set_encryption_state(wivrn_connection::encryption_state::enabled);
			return G_SOURCE_REMOVE; }, nullptr);
	}

	g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", pin.c_str()));
	return G_SOURCE_CONTINUE;
}

gboolean on_handle_disable_pairing(WivrnServer * skeleton, GDBusMethodInvocation * invocation, gpointer user_data)
{
	set_encryption_state(wivrn_connection::encryption_state::enabled);
	g_dbus_method_invocation_return_value(invocation, nullptr);
	return G_SOURCE_CONTINUE;
}

gboolean on_handle_set_client_tab(WivrnServer * skeleton, GDBusMethodInvocation * invocation, gpointer user_data)
{
	GVariant * args = g_dbus_method_invocation_get_parameters(invocation);
	char * c_tab;
	g_variant_get_child(args, 0, "s", &c_tab);
	std::string tab(c_tab);
	g_free(c_tab);

	for (auto [val, name]: magic_enum::enum_entries<stream_tab>())
	{
		if (tab == name)
		{
			wivrn_ipc_socket_main_loop->send(to_headset::stream_tab_change{.tab = val});
			g_dbus_method_invocation_return_value(invocation, nullptr);
			return G_SOURCE_CONTINUE;
		}
	}

	std::cerr << "Invalid tab name " << tab << std::endl;
	g_dbus_method_invocation_return_dbus_error(invocation, "io.github.wivrn.Server.InvalidTab", "invalid tab");
	return G_SOURCE_CONTINUE;
}

void on_bitrate(WivrnServer * server, const GParamSpec * pspec, gpointer data)
{
	auto bitrate = wivrn_server_get_bitrate(server);
	if (bitrate > 0)
		wivrn_ipc_socket_main_loop->send(to_monado::set_bitrate{bitrate});
}

void on_json_configuration(WivrnServer * server, const GParamSpec * pspec, gpointer data)
{
	const char * json = wivrn_server_get_json_configuration(server);

	std::filesystem::path config = configuration::get_config_file();
	std::filesystem::path config_new = config;
	config_new += ".new";

	{
		std::ofstream file(config_new);
		file.write(json, strlen(json));
	}

	std::error_code ec;
	std::filesystem::rename(config_new, config, ec);

	if (ec)
		std::cerr << "Failed to save configuration: " << ec.message() << std::endl;

	wivrn_server_set_steam_command(dbus_server, steam_command().c_str());
}

void expose_known_keys_on_dbus()
{
	GVariantBuilder * builder = g_variant_builder_new(G_VARIANT_TYPE("a(ssx)"));
	for (const auto & i: known_keys())
	{
		g_variant_builder_add(builder,
		                      "(ssx)",
		                      i.name.c_str(),
		                      i.public_key.c_str(),
		                      i.last_connection ? std::chrono::duration_cast<std::chrono::seconds>((*i.last_connection).time_since_epoch()).count() : 0);
	}
	GVariant * value = g_variant_new("a(ssx)", builder);
	g_variant_builder_unref(builder);
	wivrn_server_set_known_keys(dbus_server, value);
}

void on_headset_info_packet(const wivrn::from_headset::headset_info_packet & info)
{
	GVariantBuilder * builder;

	builder = g_variant_builder_new(G_VARIANT_TYPE("ad"));
	for (double rate: info.available_refresh_rates)
	{
		g_variant_builder_add(builder, "d", rate);
	}
	GVariant * value_refresh_rates = g_variant_new("ad", builder);
	g_variant_builder_unref(builder);
	wivrn_server_set_available_refresh_rates(dbus_server, value_refresh_rates);

	wivrn_server_set_preferred_refresh_rate(dbus_server, info.settings.preferred_refresh_rate);

	wivrn_server_set_bitrate(dbus_server, info.settings.bitrate_bps);

	auto speaker = info.speaker.value_or(wivrn::from_headset::headset_info_packet::audio_description{});
	wivrn_server_set_speaker_channels(dbus_server, speaker.num_channels);
	wivrn_server_set_speaker_sample_rate(dbus_server, speaker.sample_rate);

	auto mic = info.microphone.value_or(wivrn::from_headset::headset_info_packet::audio_description{});
	wivrn_server_set_mic_channels(dbus_server, mic.num_channels);
	wivrn_server_set_mic_sample_rate(dbus_server, mic.sample_rate);

	builder = g_variant_builder_new(G_VARIANT_TYPE("a(dddd)"));
	for (XrFovf fov: info.fov)
	{
		g_variant_builder_add(builder, "(dddd)", fov.angleLeft, fov.angleRight, fov.angleUp, fov.angleDown);
	}
	GVariant * value_field_of_view = g_variant_new("a(dddd)", builder);
	g_variant_builder_unref(builder);
	wivrn_server_set_field_of_view(dbus_server, value_field_of_view);

	wivrn_server_set_hand_tracking(dbus_server, info.hand_tracking);
	wivrn_server_set_eye_gaze(dbus_server, info.eye_gaze);
	wivrn_server_set_face_tracking(dbus_server, info.face_tracking != wivrn::from_headset::face_type::none);

	std::vector<const char *> codecs;
	static const std::map<video_codec, const char *> codec_names = {
	        {h264, "h264"},
	        {h265, "h265"},
	        {av1, "av1"}};
	for (video_codec codec: info.supported_codecs)
	{
		auto it = codec_names.find(codec);
		if (it != codec_names.end())
			codecs.push_back(it->second);
	}
	codecs.push_back(nullptr);
	wivrn_server_set_supported_codecs(dbus_server, codecs.data());
	wivrn_server_set_system_name(dbus_server, info.system_name.c_str());
	recorder_control_supported = info.recorder_control;
}

void on_name_acquired(GDBusConnection * connection, const gchar * name, gpointer user_data)
{
#if WIVRN_USE_SYSTEMD
	try
	{
		children = std::make_unique<systemd_units_manager>(connection, update_fsm);
	}
	catch (...)
#endif
	{
		children = std::make_unique<forked_children>(update_fsm);
	}

	dbus_server = wivrn_server_skeleton_new();

	g_signal_connect(dbus_server,
	                 "handle-disconnect",
	                 G_CALLBACK(on_handle_disconnect),
	                 NULL);

	g_signal_connect(dbus_server,
	                 "handle-quit",
	                 G_CALLBACK(on_handle_quit),
	                 NULL);

	g_signal_connect(dbus_server, "handle-recorder-command", G_CALLBACK(on_handle_recorder_command), NULL);
	g_signal_connect(dbus_server, "handle-recorder-device-take", G_CALLBACK(on_handle_recorder_device_take), NULL);
	g_signal_connect(dbus_server, "handle-recorder-list", G_CALLBACK(on_handle_recorder_list), NULL);
	g_signal_connect(dbus_server, "handle-recorder-pull", G_CALLBACK(on_handle_recorder_pull), NULL);
	g_signal_connect(dbus_server, "handle-take-command", G_CALLBACK(on_handle_take_command), NULL);

	g_signal_connect(dbus_server,
	                 "handle-revoke-key",
	                 G_CALLBACK(on_handle_revoke_key),
	                 NULL);

	g_signal_connect(dbus_server,
	                 "handle-rename-key",
	                 G_CALLBACK(on_handle_rename_key),
	                 NULL);

	if (enc_state != wivrn_connection::encryption_state::disabled)
	{
		g_signal_connect(dbus_server,
		                 "handle-enable-pairing",
		                 G_CALLBACK(on_handle_enable_pairing),
		                 NULL);

		g_signal_connect(dbus_server,
		                 "handle-disable-pairing",
		                 G_CALLBACK(on_handle_disable_pairing),
		                 NULL);
	}

	g_signal_connect(dbus_server, "handle-set-client-tab", G_CALLBACK(on_handle_set_client_tab), NULL);

	wivrn_server_set_steam_command(dbus_server, steam_command().c_str());
	wivrn_server_set_battery(dbus_server, g_variant_new("(bbd)", FALSE, FALSE, 0.0));

	on_headset_info_packet({});

	std::string config;
	try
	{
		config = configuration::read_configuration().dump();
	}
	catch (std::exception & e)
	{
		std::cerr << "Invalid configuration: " << e.what() << std::endl;
	}
	wivrn_server_set_json_configuration(dbus_server, config.c_str());

	expose_known_keys_on_dbus();

	g_signal_connect(dbus_server, "notify::json-configuration", G_CALLBACK(on_json_configuration), NULL);
	g_signal_connect(dbus_server, "notify::bitrate", G_CALLBACK(on_bitrate), NULL);

	g_dbus_interface_skeleton_export(G_DBUS_INTERFACE_SKELETON(dbus_server),
	                                 connection,
	                                 "/io/github/wivrn/Server",
	                                 NULL);

	if (enc_state != wivrn_connection::encryption_state::disabled and known_keys().empty())
		set_encryption_state(wivrn_connection::encryption_state::pairing);
	else
		set_encryption_state(enc_state);

	wivrn_server_set_client_tab(dbus_server, "");
}

auto create_dbus_connection()
{
	// When process has cap_sys_nice, DBUS_SESSION_BUS_ADDRESS is ignored by gdbus
	GError * error = nullptr;
	if (const char * bus_address = getenv("DBUS_SESSION_BUS_ADDRESS"))
	{
		auto connection = g_dbus_connection_new_for_address_sync(
		        bus_address,
		        GDBusConnectionFlags(G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION | G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT),
		        nullptr,
		        nullptr,
		        &error);
		if (error)
		{
			auto msg = std::string("Failed to connect to dbus at ") + bus_address + ": " + error->message;
			g_error_free(error);
			throw std::runtime_error(msg);
		}
		return connection;
	}
	auto connection = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
	if (error)
	{
		auto msg = std::string("Failed to connect to session bus: ") + error->message;
		g_error_free(error);
		throw std::runtime_error(msg);
	}
	return connection;
}

} // namespace

int inner_main(int argc, char * argv[], bool show_instructions)
{
	std::cerr << "WiVRn " << wivrn::display_version() << " starting" << std::endl;
	if (show_instructions)
	{
		if (auto command = steam_command(); not command.empty())
			std::cerr << "For Steam games, set command to " << command << std::endl;
	}

	std::filesystem::create_directories(socket_path().parent_path());

	if (do_active_runtime)
		active_runtime::cleanup_openxr();
	listen_socket = create_listen_socket();

	u_trace_marker_init();

	// Initialize main loop
	main_loop = g_main_loop_new(nullptr, false);
	auto main_context = g_main_loop_get_context(main_loop);

	// avahi glib integration
	AvahiGLibPoll * glib_poll = avahi_glib_poll_new(main_context, G_PRIORITY_DEFAULT);
	poll_api = avahi_glib_poll_get(glib_poll);

	// Create a socket to report monado status to the main loop
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, control_pipe_fds) < 0)
	{
		perror("socketpair");
		return wivrn_exit_code::cannot_create_socketpair;
	}
	fcntl(control_pipe_fds[0], F_SETFD, FD_CLOEXEC);
	fcntl(control_pipe_fds[1], F_SETFD, FD_CLOEXEC);
	wivrn_ipc_socket_main_loop.emplace(control_pipe_fds[0]);
	wivrn_ipc_socket_monado.emplace(control_pipe_fds[1]);

	auto control_listener = g_unix_fd_source_new(control_pipe_fds[0], GIOCondition::G_IO_IN);
	g_source_set_callback(control_listener, G_SOURCE_FUNC(&control_received), nullptr, nullptr);
	g_source_attach(control_listener, nullptr);
	g_source_unref(control_listener);

	// Initialize avahi publisher
	start_publishing();

	// Initialize listener
	start_listening();

	// Catch SIGINT & SIGTERM
	g_unix_signal_add(SIGINT, &sigint, (void *)SIGINT);
	g_unix_signal_add(SIGTERM, &sigint, (void *)SIGTERM);

	// Add dbus server
	auto connection = create_dbus_connection();
	g_bus_own_name_on_connection(connection,
	                             "io.github.wivrn.Server",
	                             G_BUS_NAME_OWNER_FLAGS_NONE,
	                             on_name_acquired,
	                             nullptr,
	                             nullptr,
	                             nullptr);

	// Initialize libnotify
	notify_init("WiVRn");

	// Main loop
	g_main_loop_run(main_loop);

	// Cleanup
	notify_uninit();
	runtime_setter.reset();
	stop_publishing();
	stop_listening();
	avahi_glib_poll_free(glib_poll);
	g_main_loop_unref(main_loop);

	std::error_code ec;
	std::filesystem::remove(socket_path(), ec);

	return wivrn_exit_code::success;
}

int main(int argc, char * argv[])
{
	CLI::App app;

	std::string config_file;
	app.add_option("-f", config_file, "configuration file")->option_text("FILE")->check(CLI::ExistingFile);
	auto version_flag = app.add_flag("--version")->description("print version and exit");
	auto no_active_runtime = app.add_flag("--no-manage-active-runtime")->description("don't set the active runtime on connection");
	auto early_active_runtime = app.add_flag("--early-active-runtime")->description("forcibly manages the active runtime even if no headset present");
	auto no_instructions = app.add_flag("--no-instructions")->group("");
	auto no_fork = app.add_flag("--no-fork")->description("disable fork to serve connection")->group("Debug");
	auto no_publish = app.add_flag("--no-publish-service")->description("disable publishing the service through avahi");
	auto no_encrypt = app.add_flag("--no-encrypt")->description("disable encryption")->group("Debug");
#if WIVRN_FEATURE_DEBUG_GUI
	auto debug_gui = app.add_flag("--debug-gui")->description("show the debug GUI")->group("Debug");
#endif

	CLI11_PARSE(app, argc, argv);

	if (*version_flag)
	{
		std::cout << "WiVRn version " << wivrn::display_version() << std::endl;
		return 0;
	}

	if (not config_file.empty())
		configuration::set_config_file(config_file);

	if (*early_active_runtime)
	{
		do_active_runtime = false;
		runtime_setter.emplace();
	}
	else
		do_active_runtime = not *no_active_runtime;

	do_fork = not *no_fork;
	if (*no_encrypt)
		enc_state = wivrn_connection::encryption_state::disabled;

	if (*no_publish)
		publication = wivrn::service_publication::none;
	else
		publication = configuration().publication;

#if WIVRN_FEATURE_DEBUG_GUI
	show_debug_gui = bool(*debug_gui);
#endif

	try
	{
		return inner_main(argc, argv, not *no_instructions);
	}
	catch (std::system_error & e)
	{
		std::cerr << e.what() << std::endl;
		if (e.code().category() == avahi_error_category())
			return wivrn_exit_code::cannot_connect_to_avahi;
	}
	catch (std::exception & e)
	{
		std::cerr << e.what() << std::endl;
		return wivrn_exit_code::unknown_error;
	}
}
