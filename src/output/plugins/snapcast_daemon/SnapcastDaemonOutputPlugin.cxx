// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

/*
 * An output that feeds one stream of the shared Snapcast server of
 * gstreamer-snapcast-rs ("gst-snapcast-daemon") over its local
 * socket.  The daemon hosts one Snapcast server for all its senders
 * (GStreamer pipelines, media servers, this output), with Snapweb and
 * groups.  It is also the MPD client of this output's partition: it
 * turns the controllers' commands (Snapweb's buttons) into MPD
 * commands and MPD's state into the stream's properties.  So this
 * output only sends audio.
 *
 * The protocol is gstreamer-snapcast-rs's docs/shared-server.md ("The
 * sender's part").  The audio carries the daemon's clock
 * (CLOCK_MONOTONIC), so MPD and the daemon run on the same host.
 *
 * Not meant for upstream MPD: it needs that daemon.
 */

#include "SnapcastDaemonOutputPlugin.hxx"
#include "output/OutputAPI.hxx"
#include "output/StreamUri.hxx"
#include "pcm/AudioParser.hxx"
#include "event/ServerSocket.hxx"
#include "lib/fmt/RuntimeError.hxx"
#include "lib/fmt/SystemError.hxx"
#include "net/AllocatedSocketAddress.hxx"
#include "net/IPv4Address.hxx"
#include "net/ToString.hxx"
#include "net/SocketError.hxx"
#include "net/UniqueSocketDescriptor.hxx"
#include "system/Error.hxx"
#include "util/Domain.hxx"
#include "util/SpanCast.hxx"
#include "Log.hxx"

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static constexpr Domain snapcast_daemon_output_domain("snapcast_daemon_output");

namespace {

/* the daemon's protocol (docs/shared-server.md) */
constexpr unsigned PROTOCOL_VERSION = 2;

enum class FrameType : uint8_t {
	HELLO = 1,
	WELCOME = 2,
	ACQUIRE = 3,
	ACQUIRED = 4,
	ERROR = 5,
	PCM = 6,
};

constexpr std::size_t MAX_FRAME_LEN = 4 << 20;

/* the frame header: the type, then the payload length (u32 LE) */
constexpr std::size_t HEADER_SIZE = 5;

/* the PCM payload starts with the timestamp (i64 LE) */
constexpr std::size_t TIMESTAMP_SIZE = 8;

/* audio is sent at most this far ahead of the clock (snapsink's
   MAX_AHEAD_USEC); the daemon adds no buffer of its own */
constexpr int64_t MAX_AHEAD_US = 200'000;

/* the first frame after a start, a pause, a seek or an underrun is
   placed this far ahead of the clock */
constexpr int64_t LEAD_US = 50'000;

/* how long to wait for a daemon that was just started */
constexpr auto SPAWN_TIMEOUT = std::chrono::seconds(5);

/* the daemon's server time: CLOCK_MONOTONIC in microseconds */
int64_t
NowUs() noexcept
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return int64_t(ts.tv_sec) * 1'000'000 + ts.tv_nsec / 1000;
}

void
PutLe(std::vector<std::byte> &dest, uint64_t value, std::size_t size) noexcept
{
	for (std::size_t i = 0; i < size; ++i)
		dest.push_back(std::byte(value >> (8 * i)));
}

/* "mpd-" and the output's name, as a Snapcast stream name */
std::string
DefaultStreamName(std::string_view output_name) noexcept
{
	std::string name = "mpd-";
	for (const char ch : output_name) {
		if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
		    ch == '-' || ch == '_')
			name.push_back(ch);
		else if (ch >= 'A' && ch <= 'Z')
			name.push_back(ch - 'A' + 'a');
		else if (name.back() != '-')
			name.push_back('-');
	}

	return name;
}

/* $XDG_RUNTIME_DIR/gst-snapcast/daemon.sock, or empty */
std::string
DefaultSocketPath() noexcept
{
	const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
	if (runtime_dir == nullptr || *runtime_dir == 0)
		return {};

	return std::string{runtime_dir} + "/gst-snapcast/daemon.sock";
}

/* $GST_SNAPCAST_DAEMON, or nullptr if unset or empty */
const char *
DaemonFromEnvironment() noexcept
{
	const char *daemon = getenv("GST_SNAPCAST_DAEMON");
	return daemon != nullptr && *daemon != 0 ? daemon : nullptr;
}

/* the executable execvp() would run for name: name itself if it
   contains a slash, else the first one in $PATH; empty if there is
   none */
std::string
FindExecutable(const std::string &name) noexcept
{
	const auto is_executable = [](const std::string &path) noexcept {
		struct stat st;
		return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
			access(path.c_str(), X_OK) == 0;
	};

	if (name.empty())
		return {};
	if (name.find('/') != std::string::npos)
		return is_executable(name) ? name : std::string{};

	const char *path = getenv("PATH");
	std::string_view rest = path != nullptr ? path : "/bin:/usr/bin";
	while (!rest.empty()) {
		const auto colon = rest.find(':');
		const std::string_view dir = rest.substr(0, colon);
		rest = colon == rest.npos ? std::string_view{} : rest.substr(colon + 1);
		if (dir.empty())
			continue;

		std::string candidate{dir};
		candidate.push_back('/');
		candidate.append(name);
		if (is_executable(candidate))
			return candidate;
	}

	return {};
}

nlohmann::json
NullIfEmpty(const std::string &value) noexcept
{
	return value.empty() ? nlohmann::json(nullptr) : nlohmann::json(value);
}

nlohmann::json
NullIfZero(unsigned value) noexcept
{
	return value == 0 ? nlohmann::json(nullptr) : nlohmann::json(value);
}

} // namespace

class SnapcastDaemonOutput final : AudioOutput {
	const std::string name;

	/* the Snapcast stream */
	const std::string stream;
	const std::string codec;
	AudioFormat format;

	/* the server; the first sender of a port decides these */
	const unsigned port, control_port, http_port, buffer_ms;
	const std::string mdns_name;

	/* how the daemon reaches this MPD */
	const std::string mpd_address, mpd_password, partition;
	const unsigned unheard_pause;

	/* the daemon */
	const std::string socket_path;
	const bool socket_configured;
	const std::string daemon_path;
	const bool daemon_configured;

	/* the "stream_uri" attribute; set in the constructor and never
	   modified */
	std::string stream_uri;

	UniqueSocketDescriptor socket;

	/* the next PCM frame, reused */
	std::vector<std::byte> frame;

	/* the timestamp of the first frame since the last start, pause,
	   seek or underrun, and the frames sent since then */
	int64_t anchor_us = 0;
	uint64_t frames = 0;
	bool anchored = false;

	/* set by Pause(), cleared by Play(); for Delay() */
	bool paused = false;

public:
	explicit SnapcastDaemonOutput(const ConfigBlock &block);

	static AudioOutput *Create(EventLoop &, const ConfigBlock &block) {
		return new SnapcastDaemonOutput(block);
	}

private:
	std::map<std::string, std::string, std::less<>> GetAttributes() const noexcept override;

	void Enable() override;
	void Disable() noexcept override;

	void Open(AudioFormat &audio_format) override;
	void Close() noexcept override;

	[[nodiscard]] std::chrono::steady_clock::duration Delay() const noexcept override;
	std::size_t Play(std::span<const std::byte> src) override;
	void Drain() override;
	void Cancel() noexcept override;
	bool Pause() override;

	int64_t NextTimestamp() const noexcept {
		return anchor_us + int64_t(frames * 1'000'000 / format.sample_rate);
	}

	/**
	 * Connect to the daemon (starting it if nobody listens) and
	 * acquire the stream.  Throws on error.
	 */
	void Connect();

	/**
	 * Connect the socket.  Returns false if nobody listens.
	 */
	bool TryConnect();

	void Handshake();
	void SpawnDaemon() const;

	void SendFrame(FrameType type, std::span<const std::byte> payload);
	void SendJson(FrameType type, const nlohmann::json &json);
	void SendPcm(int64_t timestamp, std::span<const std::byte> src);
	void SendAll(std::span<const std::byte> src);

	/* receives one frame: its type and payload */
	std::pair<FrameType, std::string> ReceiveFrame();
	void ReceiveAll(std::span<std::byte> dest);
};

/* this MPD's listener, for the default "mpd_address" */
static const ServerSocket *own_listener = nullptr;

void
SnapcastDaemonOutputSetListener(const ServerSocket &listener) noexcept
{
	own_listener = &listener;
}

#ifdef HAVE_TCP

[[gnu::pure]]
static bool
IsWildcard(SocketAddress address) noexcept
{
	switch (address.GetFamily()) {
	case AF_INET:
		return IPv4Address::Cast(address).GetNumericAddressBE() == INADDR_ANY;

#ifdef HAVE_IPV6
	case AF_INET6:
		return address.IsV6Any();
#endif

	default:
		return false;
	}
}

#endif

/**
 * How the daemon (on this host) reaches this MPD, from the addresses
 * MPD listens on: "localhost" and the port if it listens on all
 * addresses ("bind_to_address" "any" or none), else the first address
 * it is bound to, else the first local socket's path.  Unusual for an
 * output plugin, which sees only its own block; but this one's daemon
 * is the client of this very MPD.
 *
 * Throws if there is no such address (only abstract sockets).
 */
static std::string
OwnMpdAddress()
{
	if (own_listener == nullptr)
		return "localhost";

	std::string bound, local;

	for (const auto &address : own_listener->GetLocalAddresses()) {
		switch (address.GetFamily()) {
#ifdef HAVE_TCP
		case AF_INET:
#ifdef HAVE_IPV6
		case AF_INET6:
#endif
			if (IsWildcard(address))
				return fmt::format("localhost:{}", address.GetPort());

			if (bound.empty())
				bound = ToString(address);
			break;
#endif

#ifdef HAVE_UN
		case AF_LOCAL:
			if (const char *path = address.GetLocalPath();
			    path != nullptr && local.empty())
				local = path;
			break;
#endif
		}
	}

	if (!bound.empty())
		return bound;

	if (!local.empty())
		return local;

	throw std::runtime_error("MPD listens on no address the Snapcast daemon "
				 "can use; set \"mpd_address\"");
}

SnapcastDaemonOutput::SnapcastDaemonOutput(const ConfigBlock &block)
	:AudioOutput(FLAG_ENABLE_DISABLE|FLAG_PAUSE),
	 name(block.GetBlockValue("name", "")),
	 stream(block.GetBlockValue("stream", DefaultStreamName(name).c_str())),
	 codec(block.GetBlockValue("codec", "flac")),
	 port(block.GetBlockValue("port", 1704U)),
	 control_port(block.GetBlockValue("control_port", 1705U)),
	 http_port(block.GetBlockValue("http_port", 0U)),
	 buffer_ms(block.GetPositiveValue("buffer_ms", 1000U)),
	 mdns_name(block.GetBlockValue("mdns_name", "")),
	 mpd_address(block.GetBlockValue("mpd_address") != nullptr
	 ? block.GetBlockValue("mpd_address")
	 : OwnMpdAddress()),
	 mpd_password(block.GetBlockValue("mpd_password", "")),
	 partition(block.GetBlockValue("partition", "")),
	 unheard_pause(block.GetBlockValue("unheard_pause", 0U)),
	 socket_path(block.GetBlockValue("socket", DefaultSocketPath().c_str())),
	 socket_configured(block.GetBlockValue("socket") != nullptr),
	 daemon_path(block.GetBlockValue("daemon",
					 DaemonFromEnvironment() != nullptr
					 ? DaemonFromEnvironment()
					 : "gst-snapcast-daemon")),
	 daemon_configured(block.GetBlockValue("daemon") != nullptr ||
			   DaemonFromEnvironment() != nullptr)
{
	if (codec != "flac" && codec != "pcm")
		throw FmtRuntimeError("Unsupported codec {:?}, expected \"flac\" or \"pcm\"",
				      codec);

	/* the stream's format is fixed when it is acquired; MPD
	   converts to it */
	const char *format_string = block.GetBlockValue("format", "48000:16:2");
	format = ParseAudioFormat(format_string, false);
	if (!format.IsFullyDefined())
		throw FmtRuntimeError("The format {:?} must name rate, bits and channels",
				      format_string);
	if (format.format != SampleFormat::S16 &&
	    format.format != SampleFormat::S32)
		throw FmtRuntimeError("The format {:?} must have 16 or 32 bits",
				      format_string);

	if (port == 0 || port > 0xffff || control_port > 0xffff ||
	    http_port > 0xffff)
		throw std::runtime_error("Invalid port");

	const std::string path = control_port != 0
		? fmt::format("{}?control={}", stream, control_port)
		: stream;
	stream_uri = BuildStreamUri("snapcast-tcp", nullptr, port, path);

	/* errors that no retry of the output fixes stop MPD here, with
	   the others in the configuration */
	if (socket_path.empty())
		throw std::runtime_error("No XDG_RUNTIME_DIR, so no Snapcast daemon socket; "
					 "set \"socket\"");

	if (FindExecutable(daemon_path).empty()) {
		if (daemon_configured)
			throw FmtRuntimeError("The Snapcast daemon {:?} is not an executable file",
					      daemon_path);

		/* not an error: a daemon may run on its own (e.g. as a
		   systemd user service), and start after MPD */
		FmtWarning(snapcast_daemon_output_domain,
			   "The Snapcast daemon {:?} is not in PATH: the output "
			   "works only while a daemon runs; install it or set \"daemon\"",
			   daemon_path);
	}
}

std::map<std::string, std::string, std::less<>>
SnapcastDaemonOutput::GetAttributes() const noexcept
{
	return {
		{"stream_uri", stream_uri},
		{"stream_mime", "audio/x-snapcast-tcp"},
	};
}

void
SnapcastDaemonOutput::Enable()
{
	Connect();
}

void
SnapcastDaemonOutput::Disable() noexcept
{
	/* closing the connection releases the stream */
	socket.Close();
	anchored = false;
}

void
SnapcastDaemonOutput::Open(AudioFormat &audio_format)
{
	audio_format = format;

	/* lost since Enable() (a Play() that failed) */
	if (!socket.IsDefined())
		Connect();

	anchored = false;
	paused = false;
}

void
SnapcastDaemonOutput::Close() noexcept
{
	/* the connection stays: the stream stays acquired while the
	   output is enabled, so controllers can start playback */
	anchored = false;
	paused = false;
}

std::chrono::steady_clock::duration
SnapcastDaemonOutput::Delay() const noexcept
{
	if (paused)
		/* Pause() sends nothing; this only keeps MPD from
		   calling it in a busy loop */
		return std::chrono::seconds(1);

	if (!anchored)
		return std::chrono::steady_clock::duration::zero();

	const int64_t ahead = NextTimestamp() - NowUs() - MAX_AHEAD_US;
	if (ahead <= 0)
		return std::chrono::steady_clock::duration::zero();

	return std::chrono::microseconds(ahead);
}

std::size_t
SnapcastDaemonOutput::Play(std::span<const std::byte> src)
{
	paused = false;

	const std::size_t frame_size = format.GetFrameSize();
	const std::size_t max_size =
		(MAX_FRAME_LEN - TIMESTAMP_SIZE) / frame_size * frame_size;
	if (src.size() > max_size)
		src = src.first(max_size);

	/* a start, a pause, a seek or an underrun: begin again a
	   little ahead of the clock */
	const int64_t now = NowUs();
	if (!anchored || NextTimestamp() < now + LEAD_US) {
		anchor_us = now + LEAD_US;
		frames = 0;
		anchored = true;
	}

	try {
		SendPcm(NextTimestamp(), src);
	} catch (...) {
		/* the daemon went away (it crashed or was restarted):
		   connect once more, which starts a new one */
		LogError(std::current_exception(),
			 "Lost the Snapcast daemon, connecting again");
		socket.Close();
		Connect();

		anchor_us = NowUs() + LEAD_US;
		frames = 0;
		anchored = true;
		SendPcm(NextTimestamp(), src);
	}

	frames += src.size() / frame_size;
	return src.size();
}

void
SnapcastDaemonOutput::Drain()
{
	if (!anchored)
		return;

	/* what was sent is played one Snapcast buffer later; this
	   only waits for the clock to reach the end of it */
	const int64_t left = NextTimestamp() - NowUs();
	if (left > 0)
		std::this_thread::sleep_for(std::chrono::microseconds(left));
}

void
SnapcastDaemonOutput::Cancel() noexcept
{
	/* a seek: the next Play() begins again; what was sent already
	   is still heard (up to a Snapcast buffer) */
	anchored = false;
}

bool
SnapcastDaemonOutput::Pause()
{
	/* nothing is sent: the stream's clients play silence, and they
	   stay connected */
	paused = true;
	anchored = false;
	return socket.IsDefined();
}

void
SnapcastDaemonOutput::Connect()
{
	/* a daemon that is exiting (its last sender left) accepts and
	   closes at once; the second try starts a new one */
	for (unsigned attempt = 0;; ++attempt) {
		try {
			if (!TryConnect()) {
				SpawnDaemon();

				const auto deadline =
					std::chrono::steady_clock::now() + SPAWN_TIMEOUT;
				while (!TryConnect()) {
					if (std::chrono::steady_clock::now() > deadline)
						throw FmtRuntimeError("The Snapcast daemon {:?} did not start "
								      "(no socket {:?}); install it or set \"daemon\"",
								      daemon_path, socket_path);

					std::this_thread::sleep_for(std::chrono::milliseconds(100));
				}
			}

			Handshake();
			break;
		} catch (...) {
			socket.Close();
			if (attempt > 0)
				throw;

			LogError(std::current_exception(),
				 "Snapcast daemon connection failed, trying again");
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
		}
	}

	anchored = false;
}

bool
SnapcastDaemonOutput::TryConnect()
{
	UniqueSocketDescriptor s;
	if (!s.Create(AF_LOCAL, SOCK_STREAM, 0))
		throw MakeSocketError("Failed to create a socket");

	AllocatedSocketAddress address;
	address.SetLocal(socket_path);
	if (!s.Connect(address)) {
		const int e = errno;
		if (e == ENOENT || e == ECONNREFUSED)
			return false;

		throw FmtErrno(e, "Failed to connect to {:?}", socket_path);
	}

	/* bounded: a send blocks while the daemon's stream queue is
	   full (that is its backpressure), an answer can take a moment
	   (binding the ports) */
	const struct timeval send_timeout{2, 0};
	const struct timeval receive_timeout{5, 0};
	s.SetOption(SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));
	s.SetOption(SOL_SOCKET, SO_RCVTIMEO, &receive_timeout, sizeof(receive_timeout));

	socket = std::move(s);
	return true;
}

void
SnapcastDaemonOutput::Handshake()
{
	const std::string log_id = "mpd/" + name;

	SendJson(FrameType::HELLO, {
		{"version", PROTOCOL_VERSION},
		{"pid", unsigned(getpid())},
		{"log_id", log_id},
	});

	auto [type, payload] = ReceiveFrame();
	if (type == FrameType::ERROR)
		throw FmtRuntimeError("The Snapcast daemon refused: {}", payload);
	if (type != FrameType::WELCOME)
		throw FmtRuntimeError("Unexpected answer {} from the Snapcast daemon",
				      unsigned(type));

	SendJson(FrameType::ACQUIRE, {
		{"server", {
			{"port", port},
			{"buffer_ms", buffer_ms},
			{"mdns_name", NullIfEmpty(mdns_name)},
			{"control_tcp_port", NullIfZero(control_port)},
			{"control_http_port", NullIfZero(http_port)},
			{"snapweb_dir", nullptr},
		}},
		{"stream", {
			{"name", stream},
			{"codec", codec},
			{"rate", format.sample_rate},
			{"bits", format.GetSampleSize() * 8},
			{"channels", format.channels},
			{"log_id", log_id},
		}},
		{"listeners", false},
		{"mpd", {
			{"address", mpd_address},
			{"password", NullIfEmpty(mpd_password)},
			{"output", name},
			{"partition", NullIfEmpty(partition)},
			{"unheard_pause_secs", unheard_pause},
		}},
	});

	std::tie(type, payload) = ReceiveFrame();
	if (type == FrameType::ERROR) {
		const auto error = nlohmann::json::parse(payload, nullptr, false);
		const std::string message = error.is_object() && error.contains("message")
			? error["message"].get<std::string>()
			: payload;
		throw FmtRuntimeError("The Snapcast daemon refused the stream {:?}: {}",
				      stream, message);
	}
	if (type != FrameType::ACQUIRED)
		throw FmtRuntimeError("Unexpected answer {} from the Snapcast daemon",
				      unsigned(type));

	FmtInfo(snapcast_daemon_output_domain,
		"Snapcast stream {:?} acquired (the daemon controls MPD at {:?}): {}",
		stream, mpd_address, payload);
}

void
SnapcastDaemonOutput::SpawnDaemon() const
{
	/* checked here, not in the grandchild: its failed exec would
	   show only as a socket that never appears */
	const std::string executable = FindExecutable(daemon_path);
	if (executable.empty())
		throw FmtRuntimeError("Cannot start the Snapcast daemon {:?}: not found; "
				      "install it or set \"daemon\"",
				      daemon_path);

	const auto slash = socket_path.rfind('/');
	const std::string dir = slash == std::string::npos
		? std::string{"."}
		: socket_path.substr(0, slash);
	/* the daemon creates it too, but the log file needs it first */
	mkdir(dir.c_str(), 0700);

	std::vector<std::string> args{daemon_path, "--log", dir + "/daemon.log"};
	if (socket_configured) {
		args.emplace_back("--socket");
		args.push_back(socket_path);
	}

	std::vector<char *> argv;
	for (auto &arg : args)
		argv.push_back(arg.data());
	argv.push_back(nullptr);

	const pid_t pid = fork();
	if (pid < 0)
		throw MakeErrno("fork() failed");

	if (pid == 0) {
		/* the middle child: a session of its own, and gone at
		   once, so the daemon is nobody's child here (MPD never
		   reaps it); the daemon outlives MPD only until its
		   last sender is gone */
		setsid();
		if (fork() == 0) {
			const int null = open("/dev/null", O_RDWR);
			if (null >= 0) {
				dup2(null, STDIN_FILENO);
				dup2(null, STDOUT_FILENO);
				dup2(null, STDERR_FILENO);
			}

			execv(executable.c_str(), argv.data());
			_exit(127);
		}

		_exit(0);
	}

	waitpid(pid, nullptr, 0);

	FmtInfo(snapcast_daemon_output_domain,
		"Started the Snapcast daemon {:?}", daemon_path);
}

void
SnapcastDaemonOutput::SendFrame(FrameType type,
				std::span<const std::byte> payload)
{
	frame.clear();
	frame.push_back(std::byte(type));
	PutLe(frame, payload.size(), 4);
	frame.insert(frame.end(), payload.begin(), payload.end());
	SendAll(frame);
}

void
SnapcastDaemonOutput::SendJson(FrameType type, const nlohmann::json &json)
{
	const std::string payload = json.dump();
	SendFrame(type, AsBytes(payload));
}

void
SnapcastDaemonOutput::SendPcm(int64_t timestamp,
			      std::span<const std::byte> src)
{
	frame.clear();
	frame.push_back(std::byte(FrameType::PCM));
	PutLe(frame, TIMESTAMP_SIZE + src.size(), 4);
	PutLe(frame, uint64_t(timestamp), TIMESTAMP_SIZE);
	frame.insert(frame.end(), src.begin(), src.end());
	SendAll(frame);
}

void
SnapcastDaemonOutput::SendAll(std::span<const std::byte> src)
{
	if (!socket.IsDefined())
		throw std::runtime_error("Not connected to the Snapcast daemon");

	while (!src.empty()) {
		const ssize_t nbytes = socket.Send(src);
		if (nbytes < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				throw std::runtime_error("The Snapcast daemon took no audio for 2 s");

			throw MakeSocketError("Failed to send to the Snapcast daemon");
		}

		src = src.subspan(nbytes);
	}
}

std::pair<FrameType, std::string>
SnapcastDaemonOutput::ReceiveFrame()
{
	std::array<std::byte, HEADER_SIZE> header;
	ReceiveAll(header);

	std::size_t length = 0;
	for (std::size_t i = 0; i < 4; ++i)
		length |= std::size_t(header[1 + i]) << (8 * i);
	if (length > MAX_FRAME_LEN)
		throw std::runtime_error("Oversized frame from the Snapcast daemon");

	std::string payload(length, '\0');
	ReceiveAll(std::as_writable_bytes(std::span{payload}));
	return {FrameType(header[0]), std::move(payload)};
}

void
SnapcastDaemonOutput::ReceiveAll(std::span<std::byte> dest)
{
	while (!dest.empty()) {
		const ssize_t nbytes = socket.Receive(dest);
		if (nbytes < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				throw std::runtime_error("No answer from the Snapcast daemon");

			throw MakeSocketError("Failed to receive from the Snapcast daemon");
		}

		if (nbytes == 0)
			throw std::runtime_error("The Snapcast daemon closed the connection");

		dest = dest.subspan(nbytes);
	}
}

const struct AudioOutputPlugin snapcast_daemon_output_plugin = {
	"snapcast_daemon",
	nullptr,
	&SnapcastDaemonOutput::Create,
	nullptr,
};
