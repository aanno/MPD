// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#pragma once

#include <string>
#include <string_view>

/**
 * Build the value of the "stream_uri" attribute for an output
 * which serves its stream on a TCP port.
 *
 * @param scheme the URI scheme, e.g. "http"
 * @param bind_address the "bind_to_address" setting; nullptr or
 * "any" means all addresses, and then the URI's host is the
 * placeholder "<MPD>": the client replaces it with the host it used
 * to reach MPD
 * @param port the TCP port
 * @param path the path after the slash following the port (may be
 * empty)
 * @return the URI, or an empty string if the output does not
 * listen on TCP (a local socket path or an abstract socket)
 */
[[gnu::pure]]
std::string
BuildStreamUri(std::string_view scheme, const char *bind_address,
	       unsigned port, std::string_view path) noexcept;
