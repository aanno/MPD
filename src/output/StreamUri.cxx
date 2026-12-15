// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "StreamUri.hxx"
#include "util/StringAPI.hxx"

#include <fmt/format.h>

std::string
BuildStreamUri(std::string_view scheme, const char *bind_address,
	       unsigned port, std::string_view path) noexcept
{
	/* the placeholder for the host the client used to reach
	   MPD */
	std::string_view host = "<MPD>";
	if (bind_address != nullptr && !StringIsEqual(bind_address, "any")) {
		/* the same distinction as ServerSocketAddGeneric() */
		switch (bind_address[0]) {
		case '/':
		case '~':
		case '$':
		case '@':
			/* a local socket: no URI */
			return {};
		}

		host = bind_address;
	}

	const bool ipv6 = host.find(':') != host.npos;
	return fmt::format("{}://{}{}{}:{}/{}",
			   scheme,
			   ipv6 ? "[" : "", host, ipv6 ? "]" : "",
			   port, path);
}
